#include <cmath>
#include <cstring>

#include "binder/binder.h"
#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "binder/expression/parameter_expression.h"
#include "binder/query/reading_clause/bound_table_function_call.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/hnsw_index_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/mask.h"
#include "common/types/value/nested.h"
#include "expression_evaluator/expression_evaluator_utils.h"
#include "function/hnsw_index_functions.h"
#include "function/table/bind_data.h"
#include "graph/graph_entry_set.h"
#include "index/hnsw_index.h"
#include "index/hnsw_index_utils.h"
#include "main/client_context.h"
#include "parser/parser.h"
#include "planner/operator/logical_hash_join.h"
#include "planner/operator/logical_projection.h"
#include "planner/operator/logical_table_function_call.h"
#include "planner/operator/sip/logical_semi_masker.h"
#include "planner/planner.h"
#include "processor/execution_context.h"
#include "processor/operator/table_function_call.h"
#include "processor/plan_mapper.h"
#include "storage/storage_manager.h"
#include <format>

using namespace lbug::common;
using namespace lbug::binder;
using namespace lbug::function;
using namespace lbug::planner;
using namespace lbug::catalog;
using namespace lbug::processor;

namespace lbug {
namespace vector_extension {

static std::vector<LogicalType> inferInputTypes(const expression_vector& params) {
    const auto inputQueryExpression = params[2];
    std::vector<LogicalType> inputTypes;
    inputTypes.push_back(LogicalType::STRING());
    inputTypes.push_back(LogicalType::STRING());
    if (inputQueryExpression->expressionType == ExpressionType::LITERAL) {
        const auto val = inputQueryExpression->constCast<LiteralExpression>().getValue();
        inputTypes.push_back(LogicalType::ARRAY(LogicalType::FLOAT(), val.getChildrenSize()));
    } else {
        inputTypes.push_back(LogicalType::ANY());
    }
    inputTypes.push_back(LogicalType::INT64());
    return inputTypes;
}

static void validateK(int64_t val) {
    if (val <= 0) {
        throw BinderException{"The value of k must be greater than 0."};
    }
}

std::unique_ptr<TableFuncBindData> QueryHNSWIndexBindData::copy() const {
    auto bindData = std::make_unique<QueryHNSWIndexBindData>(columns);
    bindData->nodeTableEntry = nodeTableEntry;
    bindData->indexEntry = indexEntry;
    bindData->indexColumnID = indexColumnID;
    bindData->config = config;
    bindData->queryExpression = queryExpression;
    bindData->kExpression = kExpression;
    bindData->outputNode = outputNode;
    bindData->filterStatement = filterStatement;
    return bindData;
}

static std::unique_ptr<TableFuncBindData> bindFunc(main::ClientContext* context,
    const TableFuncBindInput* input) {
    auto catalog = Catalog::Get(*context);
    auto transaction = transaction::Transaction::Get(*context);
    context->setUseInternalCatalogEntry(true /* useInternalCatalogEntry */);
    const auto tableOrGraphName = input->getLiteralVal<std::string>(0);
    auto indexName = input->getLiteralVal<std::string>(1);
    // Bind graph entry and node table entry
    std::string tableName;
    std::unique_ptr<BoundStatement> boundStatement;
    if (catalog->containsTable(transaction, tableOrGraphName)) {
        tableName = tableOrGraphName;
    } else if (graph::GraphEntrySet::Get(*context)->hasGraph(tableOrGraphName)) {
        auto graphEntry = graph::GraphEntrySet::Get(*context)->getEntry(tableOrGraphName);
        std::string cypherQuery;
        if (graphEntry->type == graph::GraphEntryType::NATIVE) {
            auto& nativeEntry = graphEntry->cast<graph::ParsedNativeGraphEntry>();
            if (!nativeEntry.relInfos.empty() || nativeEntry.nodeInfos.size() != 1) {
                throw BinderException(std::format("In vector filtered search, projected graph {} "
                                                  "must contain exactly one node table.",
                    tableOrGraphName));
            }
            auto nodeInfo = nativeEntry.nodeInfos[0];
            cypherQuery = std::format("MATCH (n:`{}`) WHERE {} RETURN n", nodeInfo.tableName,
                nodeInfo.predicate);
        } else {
            DASSERT(graphEntry->type == graph::GraphEntryType::CYPHER);
            cypherQuery = graphEntry->cast<graph::ParsedCypherGraphEntry>().cypherQuery;
        }
        try {
            auto parsedStatements = parser::Parser::parseQuery(cypherQuery);
            DASSERT(parsedStatements.size() == 1);
            auto binder = Binder(context);
            boundStatement = binder.bind(*parsedStatements[0]);
        } catch (Exception& e) {
            // LCOV_EXCL_START
            throw BinderException{
                std::format("Failed to bind the filter query. Found error: {}", e.what())};
            // LCOV_EXCL_STOP
        }
        auto resultColumns = boundStatement->getStatementResult()->getColumns();
        if (resultColumns.size() != 1) {
            throw BinderException(
                std::format("The return clause of a filter query should contain "
                            "exactly one node expression. Found more than one expressions: {}.",
                    ExpressionUtil::toString(resultColumns)));
        }
        auto resultColumn = resultColumns[0];
        if (resultColumn->getDataType().getLogicalTypeID() != LogicalTypeID::NODE) {
            throw BinderException(std::format("The return clause of a filter query should be of "
                                              "type NODE. Found type {} instead.",
                resultColumn->getDataType().toString()));
        }
        auto& node = resultColumn->constCast<NodeExpression>();
        if (node.getNumEntries() != 1) {
            throw BinderException(std::format(
                "Node {} in the return clause of the filter query should have one label.",
                node.toString()));
        }
        tableName = node.getEntry(0)->getName();
    } else {
        throw BinderException(
            std::format("Cannot find table or graph named as {}.", tableOrGraphName));
    }
    auto nodeTableEntry = HNSWIndexUtils::bindNodeTable(*context, tableName);
    (void)HNSWIndexUtils::validateIndexExistence(*context, nodeTableEntry, indexName,
        HNSWIndexUtils::IndexOperation::QUERY);
    // Bind columns
    auto columnNames = std::vector<std::string>{QueryVectorIndexFunction::nnColumnName,
        QueryVectorIndexFunction::distanceColumnName};
    columnNames = TableFunction::extractYieldVariables(columnNames, input->yieldVariables);
    auto outputNode = input->binder->createQueryNode(columnNames[0], {nodeTableEntry});
    input->binder->addToScope(outputNode->toString(), outputNode);
    expression_vector columns;
    columns.push_back(outputNode->getInternalID());
    columns.push_back(input->binder->createVariable(columnNames[1], LogicalType::DOUBLE()));
    // Fill bind data
    auto bindData = std::make_unique<QueryHNSWIndexBindData>(columns);
    bindData->nodeTableEntry = nodeTableEntry;
    auto indexEntry = catalog->getIndex(transaction, nodeTableEntry->getTableID(), indexName);
    bindData->indexEntry = indexEntry;
    DASSERT(indexEntry->getPropertyIDs().size() == 1);
    auto propertyID = indexEntry->getPropertyIDs()[0];
    DASSERT(nodeTableEntry->getProperty(propertyID).getType().getLogicalTypeID() ==
            LogicalTypeID::ARRAY);
    bindData->indexColumnID = nodeTableEntry->getColumnID(propertyID);
    bindData->queryExpression = input->params[2];
    bindData->kExpression = input->params[3];
    bindData->outputNode = outputNode;
    bindData->config = QueryHNSWConfig{input->optionalParams};
    bindData->filterStatement = std::move(boundStatement);
    context->setUseInternalCatalogEntry(false /* useInternalCatalogEntry */);
    return bindData;
}

template<VectorElementType T>
static std::vector<T> convertQueryVector(const Value& value) {
    std::vector<T> queryVector;
    const auto numElements = value.getChildrenSize();
    queryVector.resize(numElements);
    for (auto i = 0u; i < numElements; i++) {
        queryVector[i] = NestedVal::getChildVal(&value, i)->getValue<T>();
    }
    return queryVector;
}

static Value evaluateParamExpr(std::shared_ptr<Expression> paramExpression,
    main::ClientContext* context, const LogicalType& expectedType) {
    std::shared_ptr<Expression> kExpr = paramExpression;
    if (paramExpression->expressionType == ExpressionType::PARAMETER) {
        kExpr = std::make_shared<LiteralExpression>(ExpressionUtil::evaluateAsLiteralValue(*kExpr),
            kExpr->getUniqueName());
    }
    Binder binder{context};
    kExpr = binder.getExpressionBinder()->implicitCastIfNecessary(kExpr, expectedType);
    return evaluator::ExpressionEvaluatorUtils::evaluateConstantExpression(kExpr, context);
}

// Reads a query vector that is given as a list of FLOATs or DOUBLEs. Going through the expression
// evaluator copies such a list, one boxed value per element, several times.
template<VectorElementType T>
static std::optional<std::vector<T>> tryReadQueryVector(const Expression& queryExpression,
    uint64_t dimension) {
    if constexpr (std::floating_point<T>) {
        const Value* value = nullptr;
        if (queryExpression.expressionType == ExpressionType::PARAMETER) {
            value = &queryExpression.constCast<ParameterExpression>().getValueRef();
        } else if (queryExpression.expressionType == ExpressionType::LITERAL) {
            value = &queryExpression.constCast<LiteralExpression>().getValueRef();
        }
        if (value == nullptr || value->isNull()) {
            return std::nullopt;
        }
        // The binder has already cast a literal to an ARRAY.
        const auto type = value->getDataType().getLogicalTypeID();
        if ((type != LogicalTypeID::LIST && type != LogicalTypeID::ARRAY) ||
            value->getChildrenSize() != dimension) {
            return std::nullopt;
        }
        std::vector<T> queryVector(dimension);
        for (auto i = 0u; i < dimension; i++) {
            const auto& element = *NestedVal::getChildVal(value, i);
            const auto elementType = element.getDataType().getLogicalTypeID();
            if (element.isNull()) {
                return std::nullopt;
            }
            if (elementType == LogicalTypeID::DOUBLE) {
                queryVector[i] = static_cast<T>(element.getValue<double>());
            } else if (elementType == LogicalTypeID::FLOAT) {
                queryVector[i] = static_cast<T>(element.getValue<float>());
            } else {
                return std::nullopt;
            }
        }
        return queryVector;
    }
    return std::nullopt;
}

template<typename T>
static std::vector<T> getQueryVector(main::ClientContext* context,
    std::shared_ptr<Expression> queryExpression, const LogicalType& indexType, uint64_t dimension) {
    if (auto queryVector = tryReadQueryVector<T>(*queryExpression, dimension)) {
        return std::move(*queryVector);
    }
    auto value = evaluateParamExpr(queryExpression, context,
        LogicalType::ARRAY(indexType.copy(), dimension));
    DASSERT(NestedVal::getChildVal(&value, 0)->getDataType() == indexType);
    return convertQueryVector<T>(value);
}

static const LogicalType& getIndexColumnType(const NodeTableCatalogEntry& nodeEntry,
    const IndexCatalogEntry& indexEntry) {
    const auto columnName = indexEntry.getPropertyIDs()[0];
    return nodeEntry.getProperty(columnName).getType();
}

// This struct wraps a vector of embedding data
// It exists so that we can match the interface for on-disk HNSW search
template<typename T>
struct HNSWRawQueryVector : GetEmbeddingsScanState {
    HNSWRawQueryVector(main::ClientContext* context, std::shared_ptr<Expression> queryExpression,
        const LogicalType& indexType, uint64_t dimension)
        : data(getQueryVector<T>(context, std::move(queryExpression), indexType, dimension)) {}

    void* getEmbeddingPtr([[maybe_unused]] const EmbeddingHandle& handle) override {
        DASSERT(!handle.isNull());
        DASSERT(handle.offsetInData == 0);
        return reinterpret_cast<void*>(data.data());
    }

    void addEmbedding(const EmbeddingHandle&) override {};
    void reclaimEmbedding(const EmbeddingHandle&) override {};

    std::vector<T> data;
};

template<ScalarQuantizationInputType T>
static void quantizeQueryVector(const std::vector<T>& src, QuantizationType quantization,
    MetricType metric, uint8_t* payloadDst, float& scaleDst, float& normSqDst) {
    constexpr float zeroScale = 0.0f;
    constexpr float zeroNormSq = 0.0f;
    double maxAbs = 0.0;
    for (const auto value : src) {
        maxAbs = std::max(maxAbs, std::abs(static_cast<double>(value)));
    }
    if (maxAbs == 0.0) {
        scaleDst = zeroScale;
        normSqDst = zeroNormSq;
        std::memset(payloadDst, 0,
            HNSWIndexUtils::getQuantizedCachedEmbeddingPayloadBytes(src.size(), quantization));
        return;
    }
    const auto maxQuantizedValue = quantization == QuantizationType::SQ8 ? 127.0 : 32767.0;
    const auto scale = static_cast<float>(maxAbs / maxQuantizedValue);
    float normSq = 0.0f;
    if (quantization == QuantizationType::SQ8) {
        for (auto i = 0u; i < src.size(); ++i) {
            const auto quantized =
                static_cast<int64_t>(std::llround(static_cast<double>(src[i]) / scale));
            const auto clamped = static_cast<int8_t>(std::clamp<int64_t>(quantized, -127, 127));
            payloadDst[i] = static_cast<uint8_t>(clamped);
            normSq += static_cast<float>(clamped) * static_cast<float>(clamped);
        }
        normSqDst = normSq;
        scaleDst = metric == MetricType::Cosine && normSq > 0.0f ? 1.0f / std::sqrt(normSq) :
                                                                    scale;
        return;
    }
    auto* payloadValues = reinterpret_cast<int16_t*>(payloadDst);
    for (auto i = 0u; i < src.size(); ++i) {
        const auto quantized =
            static_cast<int64_t>(std::llround(static_cast<double>(src[i]) / scale));
        const auto clamped = static_cast<int16_t>(std::clamp<int64_t>(quantized, -32767, 32767));
        normSq += static_cast<float>(clamped) * static_cast<float>(clamped);
        payloadValues[i] = clamped;
    }
    normSqDst = normSq;
    scaleDst = metric == MetricType::Cosine && normSq > 0.0f ? 1.0f / std::sqrt(normSq) : scale;
}

template<typename T>
struct HNSWQuantizedQueryVector : GetEmbeddingsScanState {
    HNSWQuantizedQueryVector(main::ClientContext* context,
        std::shared_ptr<Expression> queryExpression, const LogicalType& indexType,
        uint64_t dimension, QuantizationType quantization, MetricType metric)
        : data(HNSWIndexUtils::getQuantizedCachedEmbeddingStride(dimension, quantization) + 31),
          view{nullptr, 0.0f, 0.0f} {
        const auto rawVector =
            getQueryVector<T>(context, std::move(queryExpression), indexType, dimension);
        alignedData = reinterpret_cast<uint8_t*>(
            common::ceilDiv<uintptr_t>(reinterpret_cast<uintptr_t>(data.data()),
                static_cast<uintptr_t>(32)) *
            32);
        quantizeQueryVector(rawVector, quantization, metric, alignedData, view.scale, view.normSq);
        view.payload = alignedData;
    }

    void* getEmbeddingPtr([[maybe_unused]] const EmbeddingHandle& handle) override {
        DASSERT(!handle.isNull());
        DASSERT(handle.offsetInData == 0);
        return &view;
    }

    void addEmbedding(const EmbeddingHandle&) override {};
    void reclaimEmbedding(const EmbeddingHandle&) override {};

    std::vector<uint8_t> data;
    uint8_t* alignedData;
    QuantizedEmbeddingView view;
};

static offset_t tableFunc(const TableFuncInput& input, TableFuncOutput& output) {
    const auto localState = input.localState->ptrCast<QueryHNSWLocalState>();
    const auto bindData = input.bindData->constPtrCast<QueryHNSWIndexBindData>();
    // As `k` can be larger than the default vector capacity, we run the actual search in the first
    // call, and output the rest of the query result in chunks in the following calls.
    if (!localState->hasResultToOutput()) {
        const auto nodeTable = storage::StorageManager::Get(*input.context->clientContext)
                                   ->getTable(bindData->nodeTableEntry->getTableID())
                                   ->ptrCast<storage::NodeTable>();
        auto indexOpt = nodeTable->getIndex(bindData->indexEntry->getIndexName());
        DASSERT(indexOpt.has_value());
        auto& index = indexOpt.value()->cast<OnDiskHNSWIndex>();
        const auto dimension = ArrayType::getNumElements(
            getIndexColumnType(*bindData->nodeTableEntry, *bindData->indexEntry));
        auto indexType = index.getElementType();
        TypeUtils::visit(
            indexType,
            [&]<VectorElementType T>(T) {
                auto exactQueryVector = HNSWRawQueryVector<T>(input.context->clientContext,
                    bindData->queryExpression, index.getElementType(), dimension);
                auto exactQueryVectorHandle = EmbeddingHandle{0, &exactQueryVector};
                if (index.getQuantization() == QuantizationType::NONE) {
                    localState->result = index.search(
                        transaction::Transaction::Get(*input.context->clientContext),
                        exactQueryVectorHandle, exactQueryVectorHandle, localState->searchState);
                    return;
                }
                if constexpr (ScalarQuantizationInputType<T>) {
                    auto queryVector = HNSWQuantizedQueryVector<T>(input.context->clientContext,
                        bindData->queryExpression, index.getElementType(), dimension,
                        index.getQuantization(), index.getMetric());
                    auto queryVectorHandle = EmbeddingHandle{0, &queryVector};
                    localState->result =
                        index.search(transaction::Transaction::Get(*input.context->clientContext),
                            queryVectorHandle, exactQueryVectorHandle, localState->searchState);
                } else {
                    // Direct INT8 indexes reject SQ8/SQ16 at bind time.
                    UNREACHABLE_CODE;
                }
            },
            [&](auto) { UNREACHABLE_CODE; });
    }
    DASSERT(localState->result.has_value());
    if (localState->numRowsOutput >= localState->result->size()) {
        return 0;
    }
    const auto numToOutput =
        std::min(localState->result->size() - localState->numRowsOutput, DEFAULT_VECTOR_CAPACITY);
    for (auto i = 0u; i < numToOutput; i++) {
        const auto& [nodeOffset, distance] =
            localState->result.value()[i + localState->numRowsOutput];
        output.dataChunk.getValueVectorMutable(0).setValue<internalID_t>(i,
            internalID_t{nodeOffset, bindData->nodeTableEntry->getTableID()});
        output.dataChunk.getValueVectorMutable(1).setValue<double>(i, distance);
    }
    localState->numRowsOutput += numToOutput;
    output.dataChunk.state->getSelVectorUnsafe().setToUnfiltered(numToOutput);
    return numToOutput;
}

static std::unique_ptr<TableFuncSharedState> initQueryHNSWSharedState(
    const TableFuncInitSharedStateInput& input) {
    const auto bindData = input.bindData->constPtrCast<QueryHNSWIndexBindData>();
    auto context = input.context->clientContext;
    auto nodeTable = storage::StorageManager::Get(*context)
                         ->getTable(bindData->nodeTableEntry->getTableID())
                         ->ptrCast<storage::NodeTable>();
    // NB: TableStats::getTableCard() is an estimated (possibly stale) cardinality and must not
    // be used to size the visited bitmap. Use the exact row count instead. VisitedState is
    // additionally bounds-checked and auto-growing, so a stale size cannot overflow.
    auto numNodes =
        nodeTable->getNumTotalRows(transaction::Transaction::Get(*context));
    return std::make_unique<QueryHNSWIndexSharedState>(nodeTable, numNodes);
}

std::unique_ptr<TableFuncLocalState> initQueryHNSWLocalState(
    const TableFuncInitLocalStateInput& input) {
    const auto hnswBindData = input.bindData.constPtrCast<QueryHNSWIndexBindData>();
    const auto hnswSharedState = input.sharedState.ptrCast<QueryHNSWIndexSharedState>();
    auto context = input.clientContext;
    auto val = evaluateParamExpr(hnswBindData->kExpression, context, LogicalType::INT64());
    auto k = ExpressionUtil::getExpressionVal<int64_t>(*hnswBindData->kExpression, val,
        LogicalType::INT64(), validateK);
    auto upperRelTableName = HNSWIndexUtils::getUpperGraphTableName(
        hnswBindData->nodeTableEntry->getTableID(), hnswBindData->indexEntry->getIndexName());
    auto lowerRelTableName = HNSWIndexUtils::getLowerGraphTableName(
        hnswBindData->nodeTableEntry->getTableID(), hnswBindData->indexEntry->getIndexName());
    auto catalog = Catalog::Get(*context);
    auto upperRelTableEntry =
        catalog
            ->getTableCatalogEntry(transaction::Transaction::Get(*context), upperRelTableName, true)
            ->ptrCast<RelGroupCatalogEntry>();
    auto lowerRelTableEntry =
        catalog
            ->getTableCatalogEntry(transaction::Transaction::Get(*context), lowerRelTableName, true)
            ->ptrCast<RelGroupCatalogEntry>();
    const auto& indexConfig =
        hnswBindData->indexEntry->getAuxInfo().cast<HNSWIndexAuxInfo>().config;
    auto indexOpt = hnswSharedState->nodeTable->getIndex(hnswBindData->indexEntry->getIndexName());
    DASSERT(indexOpt.has_value());
    auto& index = indexOpt.value()->cast<OnDiskHNSWIndex>();
    auto quantizedEmbeddings =
        index.getOrCreateQuantizedEmbeddings(context, hnswSharedState->numNodes);
    HNSWSearchState searchState{context, hnswBindData->nodeTableEntry, upperRelTableEntry,
        lowerRelTableEntry, *hnswSharedState->nodeTable, hnswBindData->indexColumnID,
        hnswSharedState->numNodes, static_cast<uint64_t>(k), hnswBindData->config, indexConfig,
        true, std::move(quantizedEmbeddings)};
    const auto tableID = hnswBindData->nodeTableEntry->getTableID();
    auto& semiMasks = hnswSharedState->semiMasks;
    if (semiMasks.containsTableID(tableID)) {
        semiMasks.pin(tableID);
        searchState.semiMask = semiMasks.getPinnedMask();
    }
    return std::make_unique<QueryHNSWLocalState>(std::move(searchState));
}

static void getLogicalPlan(Planner* planner, const BoundReadingClause& readingClause,
    const expression_vector& predicates, LogicalPlan& plan) {
    auto& call = readingClause.constCast<BoundTableFunctionCall>();
    auto bindData = call.getBindData()->constPtrCast<QueryHNSWIndexBindData>();
    auto op = std::make_shared<LogicalTableFunctionCall>(call.getTableFunc(), bindData->copy());
    if (bindData->filterStatement != nullptr) {
        auto& node = bindData->filterStatement->getSingleColumnExpr()->constCast<NodeExpression>();
        auto filterPlan = planner->planStatement(*bindData->filterStatement);
        auto root = filterPlan.getLastOperator();
        DASSERT(root->getOperatorType() == LogicalOperatorType::PROJECTION);
        auto projection = root->ptrCast<LogicalProjection>();
        DASSERT(projection->getExpressionsToProject().size() == 1);
        auto expr = projection->getExpressionsToProject()[0];
        DASSERT(expr->getDataType().getLogicalTypeID() == LogicalTypeID::NODE);
        auto nodeID = expr->constCast<NodeExpression>().getInternalID();
        projection->setExpressionsToProject({nodeID});
        // Pre-append semi mask before projection
        filterPlan.setLastOperator(projection->getChild(0));
        planner->appendNodeSemiMask(SemiMaskTargetType::SCAN_NODE, node, filterPlan);
        auto& semiMasker = filterPlan.getLastOperator()->cast<LogicalSemiMasker>();
        semiMasker.addTarget(op.get());
        projection->setChild(0, filterPlan.getLastOperator());
        projection->computeFactorizedSchema();
        filterPlan.setLastOperator(root);
        planner->appendDummySink(filterPlan);
        op->addChild(filterPlan.getLastOperator());
    }
    op->computeFactorizedSchema();
    planner->planReadOp(op, predicates, plan);
    auto nodeOutput = bindData->outputNode->ptrCast<NodeExpression>();
    DASSERT(nodeOutput != nullptr);
    planner->getCardinliatyEstimatorUnsafe().init(*nodeOutput);
    auto scanPlan = planner->getNodePropertyScanPlan(*nodeOutput);
    if (scanPlan.isEmpty()) {
        return;
    }
    expression_vector joinConditions;
    joinConditions.push_back(nodeOutput->getInternalID());
    planner->appendHashJoin(joinConditions, JoinType::INNER, scanPlan, plan, plan);
    plan.getLastOperator()->cast<LogicalHashJoin>().getSIPInfoUnsafe().direction =
        SIPDirection::FORCE_BUILD_TO_PROBE;
}

static std::unique_ptr<PhysicalOperator> getPhysicalPlan(PlanMapper* planMapper,
    const LogicalOperator* logicalOp) {
    auto op = TableFunction::getPhysicalPlan(planMapper, logicalOp);
    auto sharedState = op->constCast<TableFunctionCall>().getSharedState();
    auto bindData = logicalOp->constPtrCast<LogicalTableFunctionCall>()
                        ->getBindData()
                        ->constPtrCast<QueryHNSWIndexBindData>();
    // Map node predicate pipeline
    if (bindData->filterStatement != nullptr) {
        sharedState->semiMasks.addMask(bindData->nodeTableEntry->getTableID(),
            SemiMaskUtil::createMask(bindData->numRows));
        planMapper->addOperatorMapping(logicalOp, op.get());
        DASSERT(logicalOp->getNumChildren() == 1);
        auto logicalRoot = logicalOp->getChild(0);
        auto root = planMapper->mapOperator(logicalRoot.get());
        op->addChild(std::move(root));
        planMapper->eraseOperatorMapping(logicalOp);
    }
    return op;
}

static function_set getQueryVectorIndexFunctionSet(const char* name) {
    function_set functionSet;
    std::vector inputTypes{LogicalTypeID::STRING, LogicalTypeID::STRING, LogicalTypeID::ARRAY,
        LogicalTypeID::INT64};
    auto tableFunction = std::make_unique<TableFunction>(name, inputTypes);
    tableFunction->tableFunc = tableFunc;
    tableFunction->bindFunc = bindFunc;
    tableFunction->initSharedStateFunc = initQueryHNSWSharedState;
    tableFunction->initLocalStateFunc = initQueryHNSWLocalState;
    tableFunction->canParallelFunc = [] { return false; };
    tableFunction->getLogicalPlanFunc = getLogicalPlan;
    tableFunction->getPhysicalPlanFunc = getPhysicalPlan;
    tableFunction->inferInputTypes = inferInputTypes;
    functionSet.push_back(std::move(tableFunction));
    return functionSet;
}

function_set QueryVectorIndexFunction::getFunctionSet() {
    return getQueryVectorIndexFunctionSet(QueryVectorIndexFunction::name);
}

function_set AnnSearchFunction::getFunctionSet() {
    return getQueryVectorIndexFunctionSet(AnnSearchFunction::name);
}

} // namespace vector_extension
} // namespace lbug
