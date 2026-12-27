#include "function/create_fts_index.h"

#include <functional>

#include "binder/expression/literal_expression.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "catalog/catalog_entry/rel_group_catalog_entry.h"
#include "catalog/fts_index_catalog_entry.h"
#include "common/constants.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "common/types/value/nested.h"
#include "function/count_terms.h"
#include "function/fts_bind_data.h"
#include "function/fts_config.h"
#include "function/fts_index_utils.h"
#include "function/gds/gds_task.h"
#include "function/gds/gds_utils.h"
#include "function/table/bind_data.h"
#include "function/table/bind_input.h"
#include "function/table/simple_table_function.h"
#include "graph/graph_entry.h"
#include "graph/on_disk_graph.h"
#include "index/fts_index.h"
#include "index/fts_internal_table_info.h"
#include "main/fts_extension.h"
#include "processor/execution_context.h"
#include "storage/storage_manager.h"
#include "utils/fts_utils.h"
#include <format>

namespace lbug {
namespace fts_extension {

using namespace lbug::common;
using namespace lbug::main;
using namespace lbug::function;

struct CreateFTSBindData final : FTSBindData {
    std::vector<property_id_t> propertyIDs;
    CreateFTSConfig createFTSConfig;

    CreateFTSBindData(std::string tableName, table_id_t tableID, std::string indexName,
        std::vector<property_id_t> propertyIDs, CreateFTSConfig createFTSConfig)
        : FTSBindData{std::move(tableName), tableID, std::move(indexName),
              binder::expression_vector{}},
          propertyIDs{std::move(propertyIDs)}, createFTSConfig{std::move(createFTSConfig)} {}

    std::unique_ptr<TableFuncBindData> copy() const override {
        return std::make_unique<CreateFTSBindData>(*this);
    }
};

static std::vector<property_id_t> bindProperties(const catalog::NodeTableCatalogEntry& entry,
    const std::shared_ptr<binder::Expression>& properties) {
    auto propertyValue = properties->constPtrCast<binder::LiteralExpression>()->getValue();
    std::vector<property_id_t> result;
    for (auto i = 0u; i < propertyValue.getChildrenSize(); i++) {
        auto propertyName = NestedVal::getChildVal(&propertyValue, i)->toString();
        if (!entry.containsProperty(propertyName)) {
            throw BinderException{std::format("Property: {} does not exist in table {}.",
                propertyName, entry.getName())};
        }
        if (entry.getProperty(entry.getPropertyID(propertyName)).getType() !=
            LogicalType::STRING()) {
            throw BinderException{"Full text search index can only be built on string properties."};
        }
        result.push_back(entry.getPropertyID(propertyName));
    }
    return result;
}

// Drops internal-only residue left behind by an interrupted CREATE/DROP so a failed
// CREATE can simply be retried in place. The catalog index entry is written last
// during CREATE, so an internal table present without an index entry is residue
// (bind already validated the index itself doesn't exist) — with two safeguards:
// (1) tables visible in the regular catalog are genuine user tables and still raise;
// (2) remaining candidates are dropped only if their schema exactly matches the FTS
// internal schema, so a misfiled user table can never be dropped silently. (A
// useInternalCatalogEntry leak on failed statements — reset at the end of
// ClientContext::query but not on its exception path — can misfile later user DDL
// into the internal set; see the save/restore in createFTSIndexQuery.)
static bool hasExactProperties(const catalog::TableCatalogEntry& entry,
    const std::vector<std::pair<std::string, common::LogicalTypeID>>& expected) {
    if (entry.getNumProperties() != expected.size()) {
        return false;
    }
    for (auto& prop : entry.getProperties()) {
        auto it = std::find_if(expected.begin(), expected.end(), [&](auto& e) {
            return common::StringUtils::caseInsensitiveEquals(e.first, prop.getName());
        });
        if (it == expected.end() || prop.getType().getLogicalTypeID() != it->second) {
            return false;
        }
    }
    return true;
}

static bool isResidueNodeTable(catalog::TableCatalogEntry* entry, const std::string& pkName,
    const std::vector<std::pair<std::string, common::LogicalTypeID>>& expectedProps) {
    if (entry->getTableType() != common::TableType::NODE) {
        return false;
    }
    auto& nodeEntry = entry->constCast<catalog::NodeTableCatalogEntry>();
    return common::StringUtils::caseInsensitiveEquals(nodeEntry.getPrimaryKeyName(), pkName) &&
           hasExactProperties(*entry, expectedProps);
}

static bool isResidueAppearsInTable(catalog::Catalog* catalog,
    const transaction::Transaction* transaction, catalog::TableCatalogEntry* entry,
    const std::string& termsTableName, const std::string& docsTableName) {
    if (entry->getTableType() != common::TableType::REL) {
        return false;
    }
    auto& relGroup = entry->constCast<catalog::RelGroupCatalogEntry>();
    auto& infos = relGroup.getRelEntryInfos();
    if (infos.size() != 1) {
        return false;
    }
    // When both endpoint tables exist, require exact endpoint match; when an endpoint
    // is missing the rel table is orphaned and dropping it is still the safe repair.
    if (catalog->containsTable(transaction, termsTableName) &&
        catalog->containsTable(transaction, docsTableName)) {
        auto termsID = catalog->getTableCatalogEntry(transaction, termsTableName)->getTableID();
        auto docsID = catalog->getTableCatalogEntry(transaction, docsTableName)->getTableID();
        if (infos[0].nodePair.srcTableID != termsID || infos[0].nodePair.dstTableID != docsID) {
            return false;
        }
    }
    // Every rel table also has the internal _ID property.
    return hasExactProperties(*entry,
        {{common::InternalKeyword::ID, common::LogicalTypeID::INTERNAL_ID},
            {"tf", common::LogicalTypeID::UINT64}});
}

static std::string dropResidueStatements(ClientContext& context, table_id_t tableID,
    const std::string& indexName, const StopWordsTableInfo& stopWordsInfo) {
    auto catalog = catalog::Catalog::Get(context);
    auto transaction = transaction::Transaction::Get(context);
    auto docsTableName = FTSUtils::getDocsTableName(tableID, indexName);
    auto termsTableName = FTSUtils::getTermsTableName(tableID, indexName);
    auto appearsInfoTableName = FTSUtils::getAppearsInfoTableName(tableID, indexName);
    auto appearsInTableName = FTSUtils::getAppearsInTableName(tableID, indexName);
    std::string query;
    // Throws if tableName is a genuine user table; emits a guarded DROP if it is
    // schema-confirmed residue; emits nothing if the name is free. isResidue must
    // exactly mirror the CREATE statements below.
    auto maybeDropTable = [&](const std::string& tableName,
                              const std::function<bool(catalog::TableCatalogEntry*)>& isResidue) {
        if (catalog->containsTable(transaction, tableName, false /* useInternal */)) {
            throw BinderException{
                std::format("Table: {} already exists. Please drop or rename the table before "
                            "creating a full text search index.",
                    tableName)};
        }
        if (!catalog->containsTable(transaction, tableName)) {
            return;
        }
        auto entry = catalog->getTableCatalogEntry(transaction, tableName);
        if (!isResidue(entry)) {
            throw BinderException{
                std::format("Table: {} already exists. Please drop or rename the table before "
                            "creating a full text search index.",
                    tableName)};
        }
        query += std::format("DROP TABLE IF EXISTS {};", StringUtils::quoteIdentifier(tableName));
    };
    // Drop the rel table before the node tables it references.
    maybeDropTable(appearsInTableName, [&](catalog::TableCatalogEntry* entry) {
        return isResidueAppearsInTable(catalog, transaction, entry, termsTableName, docsTableName);
    });
    maybeDropTable(appearsInfoTableName, [](catalog::TableCatalogEntry* entry) {
        std::vector<std::pair<std::string, common::LogicalTypeID>> properties{
            {"ID", common::LogicalTypeID::SERIAL}, {"term", common::LogicalTypeID::STRING},
            {"docID", common::LogicalTypeID::INT64}};
        // Earlier versions created the table without tf.
        if (isResidueNodeTable(entry, "ID", properties)) {
            return true;
        }
        properties.emplace_back("tf", common::LogicalTypeID::UINT64);
        return isResidueNodeTable(entry, "ID", properties);
    });
    maybeDropTable(docsTableName, [](catalog::TableCatalogEntry* entry) {
        return isResidueNodeTable(entry, "docID",
            {{"docID", common::LogicalTypeID::INT64}, {"len", common::LogicalTypeID::UINT64}});
    });
    maybeDropTable(termsTableName, [](catalog::TableCatalogEntry* entry) {
        return isResidueNodeTable(entry, "term",
            {{"term", common::LogicalTypeID::STRING}, {"df", common::LogicalTypeID::UINT64}});
    });
    // The shared default stopwords table is idempotent (IF NOT EXISTS + MERGE) and
    // must never be dropped; only per-index copies are residue candidates.
    if (stopWordsInfo.source != StopWordsSource::DEFAULT) {
        maybeDropTable(stopWordsInfo.tableName, [](catalog::TableCatalogEntry* entry) {
            return isResidueNodeTable(entry, "sw", {{"sw", common::LogicalTypeID::STRING}});
        });
    }
    return query;
}

static std::unique_ptr<TableFuncBindData> bindFunc(ClientContext* context,
    const TableFuncBindInput* input) {
    FTSIndexUtils::validateAutoTransaction(*context, CreateFTSFunction::name);
    FTSIndexUtils::validateWritable(*context);
    auto indexName = input->getLiteralVal<std::string>(1);
    auto nodeTableEntry = FTSIndexUtils::bindNodeTable(*context,
        input->getLiteralVal<std::string>(0), indexName, FTSIndexUtils::IndexOperation::CREATE);
    auto propertyIDs = bindProperties(*nodeTableEntry, input->getParam(2));
    auto createFTSConfig =
        CreateFTSConfig{*context, nodeTableEntry->getTableID(), indexName, input->optionalParams};
    return std::make_unique<CreateFTSBindData>(nodeTableEntry->getName(),
        nodeTableEntry->getTableID(), indexName, std::move(propertyIDs),
        std::move(createFTSConfig));
}

static std::string createStopWordsTable([[maybe_unused]] const ClientContext& context,
    const StopWordsTableInfo& info) {
    std::string query = "";
    switch (info.source) {
    case StopWordsSource::DEFAULT: {
        // Always generate CREATE TABLE IF NOT EXISTS and MERGE statements.
        // They are idempotent and safe to execute multiple times during import.
        query += std::format("CREATE NODE TABLE IF NOT EXISTS {} (sw STRING, PRIMARY KEY(sw));",
            StringUtils::quoteIdentifier(info.tableName));
        std::string stopWordList = "[";
        for (auto& stopWord : StopWords::getDefaultStopWords()) {
            stopWordList += std::format("\"{}\",", stopWord);
        }
        stopWordList.back() = ']';
        query += std::format("UNWIND {} AS word MERGE (s:{} {{sw: word}});", stopWordList,
            StringUtils::quoteIdentifier(info.tableName));
    } break;
    case StopWordsSource::TABLE: {
        query += std::format("CREATE NODE TABLE {} (sw STRING, PRIMARY KEY(sw));",
            StringUtils::quoteIdentifier(info.tableName));
        query += std::format("COPY {} FROM (MATCH (c:{}) RETURN c.*);",
            StringUtils::quoteIdentifier(info.tableName),
            StringUtils::quoteIdentifier(info.stopWords));
    } break;
    case StopWordsSource::FILE: {
        query += std::format("CREATE NODE TABLE {} (sw STRING, PRIMARY KEY(sw));",
            StringUtils::quoteIdentifier(info.tableName));
        query += std::format("COPY {} FROM '{}';", StringUtils::quoteIdentifier(info.tableName),
            FTSUtils::escapeCypherString(info.stopWords));
    } break;
    default:
        UNREACHABLE_CODE;
    }
    return query;
}

// Returns the expression for the terms of a document `b` and how often each occurs in it.
static std::string getCountTermsExpression(const CreateFTSBindData& bindData,
    const catalog::TableCatalogEntry& tableEntry) {
    const auto tokenizeMacro = StringUtils::quoteIdentifier(
        FTSUtils::getTokenizeMacroName(bindData.tableID, bindData.indexName));
    std::string tokens;
    for (auto& propertyID : bindData.propertyIDs) {
        tokens += std::format("{}{}(b.{})", tokens.empty() ? "" : ", ", tokenizeMacro,
            StringUtils::quoteIdentifier(tableEntry.getProperty(propertyID).getName()));
    }
    return std::format("{}([{}], '{}', '{}')", CountTermsFunction::name, tokens,
        FTSUtils::escapeCypherString(bindData.createFTSConfig.stemmer),
        FTSUtils::escapeCypherString(bindData.createFTSConfig.stopWordsTableInfo.tableName));
}

std::string createFTSIndexQuery(ClientContext& context, const TableFuncBindData& bindData) {
    auto ftsBindData = bindData.constPtrCast<CreateFTSBindData>();
    auto tableID = ftsBindData->tableID;
    auto indexName = ftsBindData->indexName;
    context.setUseInternalCatalogEntry(true /* useInternalCatalogEntry */);
    // The build runs in one transaction, so a step that fails rolls back the steps before it.
    // _CREATE_FTS_INDEX runs after the commit because a rollback would not remove the index it
    // adds to the node table.
    std::string query = "BEGIN TRANSACTION;";
    // Self-heal schema-confirmed residue from an interrupted CREATE/DROP before rebuilding.
    // Save/restore the internal-catalog flag: dropResidueStatements throws on user-table
    // collisions, and ClientContext only resets the flag on the success path, so
    // without this a failed CREATE would misfile later user DDL into the internal set.
    auto prevUseInternalCatalogEntry = context.useInternalCatalogEntry();
    try {
        query += dropResidueStatements(context, tableID, indexName,
            ftsBindData->createFTSConfig.stopWordsTableInfo);
    } catch (...) {
        context.setUseInternalCatalogEntry(prevUseInternalCatalogEntry);
        throw;
    }
    // An existing tokenize macro comes from IMPORT DATABASE, an interrupted CREATE, or an index of
    // the same name dropped by an earlier version; it is replaced so the bulk build tokenizes with
    // this index's options.
    query += FTSUtils::dropTokenizeMacroQuery(context, tableID, indexName);
    // TOKENIZE(text, tokenizer, extra_param)
    query += std::format(R"(CREATE MACRO {}(query) AS
                            TOKENIZE(lower(regexp_replace(CAST(query as STRING), '{}', ' ', 'g')), '{}', '{}');)",
        StringUtils::quoteIdentifier(FTSUtils::getTokenizeMacroName(tableID, indexName)),
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.ignorePattern),
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.tokenizerInfo.tokenizer),
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.tokenizerInfo.jiebaDictDir));

    // Create the stop words table if not exists, or the user is not using the default english
    // one.
    query += createStopWordsTable(context, ftsBindData->createFTSConfig.stopWordsTableInfo);

    auto tableName = ftsBindData->tableName;
    auto tableEntry = catalog::Catalog::Get(context)->getTableCatalogEntry(
        transaction::Transaction::Get(context), tableName);

    // Create the appears_info table which serves as a temporary table to store how often each term
    // occurs in each document.
    auto appearsInfoTableName = FTSUtils::getAppearsInfoTableName(tableID, indexName);
    query += std::format("CREATE NODE TABLE {} (ID SERIAL, term STRING, docID INT64, tf UINT64, "
                         "PRIMARY KEY(ID));",
        StringUtils::quoteIdentifier(appearsInfoTableName));
    query += std::format("COPY {} FROM (MATCH (b:{}) "
                         "WITH OFFSET(ID(b)) AS id, {} AS terms "
                         "UNWIND terms AS t "
                         "RETURN t.term, id, t.tf);",
        StringUtils::quoteIdentifier(appearsInfoTableName), StringUtils::quoteIdentifier(tableName),
        getCountTermsExpression(*ftsBindData, *tableEntry));

    auto docsTableName = FTSUtils::getDocsTableName(tableID, indexName);
    // Create the docs table which records the number of words in each document.
    query += std::format("CREATE NODE TABLE {} (docID INT64, len UINT64, primary key(docID));",
        StringUtils::quoteIdentifier(docsTableName));
    query += std::format("COPY {} FROM "
                         "(MATCH (t:{}) "
                         "RETURN t.docID, CAST(sum(t.tf) AS UINT64)); ",
        StringUtils::quoteIdentifier(docsTableName),
        StringUtils::quoteIdentifier(appearsInfoTableName));

    auto termsTableName = FTSUtils::getTermsTableName(tableID, indexName);
    // Create the dic table which records all distinct terms and their document frequency.
    query += std::format("CREATE NODE TABLE {} (term STRING, df UINT64, PRIMARY KEY(term));",
        StringUtils::quoteIdentifier(termsTableName));
    query += std::format("COPY {} FROM "
                         "(MATCH (t:{}) "
                         "RETURN t.term, CAST(count(*) AS UINT64));",
        StringUtils::quoteIdentifier(termsTableName),
        StringUtils::quoteIdentifier(appearsInfoTableName));

    auto appearsInTableName = FTSUtils::getAppearsInTableName(tableID, indexName);
    // Finally, create a terms table that records the documents in which the terms appear, along
    // with the frequency of each term.
    query += std::format("CREATE REL TABLE {} (FROM {} TO {}, tf UINT64);",
        StringUtils::quoteIdentifier(appearsInTableName),
        StringUtils::quoteIdentifier(termsTableName), StringUtils::quoteIdentifier(docsTableName));
    query += std::format("COPY {} FROM ("
                         "MATCH (b:{}) "
                         "RETURN b.term, b.docID, b.tf);",
        StringUtils::quoteIdentifier(appearsInTableName),
        StringUtils::quoteIdentifier(appearsInfoTableName));

    // Drop the intermediate appears_info table.
    query += std::format("DROP TABLE {};", StringUtils::quoteIdentifier(appearsInfoTableName));
    query += "COMMIT;";
    std::string properties = "[";
    for (auto i = 0u; i < ftsBindData->propertyIDs.size(); i++) {
        auto propertyName = tableEntry->getProperty(ftsBindData->propertyIDs[i]).getName();
        properties += std::format("'{}'", FTSUtils::escapeCypherString(propertyName));
        if (i != ftsBindData->propertyIDs.size() - 1) {
            properties += ", ";
        }
    }
    properties += "]";
    std::string params;
    params += std::format("stemmer := '{}', ",
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.stemmer));
    params += std::format("stopWords := '{}', ",
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.stopWordsTableInfo.stopWords));
    params += std::format("ignore_pattern := '{}', ",
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.ignorePattern));
    params += std::format("tokenizer := '{}', ",
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.tokenizerInfo.tokenizer));
    params += std::format("jieba_dict_dir := '{}'",
        FTSUtils::escapeCypherString(ftsBindData->createFTSConfig.tokenizerInfo.jiebaDictDir));
    query += std::format("CALL _CREATE_FTS_INDEX('{}', '{}', {}, {});",
        FTSUtils::escapeCypherString(tableName), FTSUtils::escapeCypherString(indexName),
        properties, params);
    query += std::format("RETURN 'Index {} has been created.' as result;",
        FTSUtils::escapeCypherString(indexName));
    return query;
}

class LenComputeSharedState {
public:
    LenComputeSharedState() : totalLen{0}, numDocs{0} {}

    std::atomic<uint64_t> totalLen;
    std::atomic<idx_t> numDocs;
};

class LenCompute final : public VertexCompute {
public:
    explicit LenCompute(LenComputeSharedState* sharedState) : sharedState{sharedState} {}

    void vertexCompute(const graph::VertexScanState::Chunk& chunk) override;

    std::unique_ptr<VertexCompute> copy() override {
        return std::make_unique<LenCompute>(sharedState);
    }

private:
    LenComputeSharedState* sharedState;
};

void LenCompute::vertexCompute(const graph::VertexScanState::Chunk& chunk) {
    auto nodeIDs = chunk.getNodeIDs();
    auto len = chunk.getProperties<uint64_t>(0);
    for (auto i = 0u; i < nodeIDs.size(); i++) {
        sharedState->totalLen += len[i];
        sharedState->numDocs++;
    }
}

// Do vertex compute to get the numDocs and avgDocLen.
static offset_t tableFunc(const TableFuncInput& input, TableFuncOutput&) {
    auto& bindData = *input.bindData->constPtrCast<CreateFTSBindData>();
    auto& context = *input.context;
    auto transaction = transaction::Transaction::Get(*context.clientContext);
    auto catalog = catalog::Catalog::Get(*context.clientContext);
    auto docTableName = FTSUtils::getDocsTableName(bindData.tableID, bindData.indexName);
    auto docTableEntry = catalog->getTableCatalogEntry(transaction, docTableName);
    graph::NativeGraphEntry entry{{docTableEntry}, {} /* relTableEntries */};
    graph::OnDiskGraph graph(context.clientContext, std::move(entry));
    auto sharedState = LenComputeSharedState{};
    LenCompute lenCompute{&sharedState};
    GDSUtils::runVertexCompute(&context, GDSDensityState::DENSE, &graph, lenCompute,
        std::vector<std::string>{InternalCreateFTSFunction::DOC_LEN_PROP_NAME});
    auto numDocs = sharedState.numDocs.load();
    auto avgDocLen = numDocs == 0 ? 0 : static_cast<double>(sharedState.totalLen.load()) / numDocs;
    auto ftsConfig = bindData.createFTSConfig.getFTSConfig();
    auto indexEntry = std::make_unique<catalog::IndexCatalogEntry>(FTSIndexCatalogEntry::TYPE_NAME,
        bindData.tableID, bindData.indexName, bindData.propertyIDs,
        std::make_unique<FTSIndexAuxInfo>(ftsConfig));
    catalog->createIndex(transaction, std::move(indexEntry));

    auto storageManager = storage::StorageManager::Get(*context.clientContext);
    auto nodeTable = storageManager->getTable(bindData.tableID)->ptrCast<storage::NodeTable>();
    auto tableEntry = catalog->getTableCatalogEntry(transaction, bindData.tableID);
    std::vector<column_id_t> columnIDs;
    std::vector<PhysicalTypeID> columnTypes;
    for (auto& propertyID : bindData.propertyIDs) {
        columnIDs.push_back(tableEntry->getColumnID(propertyID));
        columnTypes.push_back(PhysicalTypeID::STRING);
    }
    auto ftsIndexType = FTSIndex::getIndexType();
    storage::IndexInfo indexInfo{bindData.indexName, ftsIndexType.typeName, nodeTable->getTableID(),
        std::move(columnIDs), std::move(columnTypes),
        ftsIndexType.constraintType == storage::IndexConstraintType::PRIMARY,
        ftsIndexType.definitionType == storage::IndexDefinitionType::BUILTIN};
    auto storageInfo = std::make_unique<FTSStorageInfo>(numDocs, avgDocLen,
        nodeTable->getNumTotalRows(transaction::Transaction::Get(*context.clientContext)));
    auto onDiskIndex = std::make_unique<FTSIndex>(std::move(indexInfo), std::move(storageInfo),
        std::move(ftsConfig), context.clientContext);
    // A torn DROP_FTS_INDEX (process died before the drop was checkpointed) leaves the
    // index holder in the NodeTable while its catalog entry is gone: WAL replay removes
    // only the catalog entry, so a later CREATE sees a holder with no catalog entry (the
    // "cross-set residue" state documented on NodeTable::addIndex). The catalog existence
    // check has already passed at bind time, so any holder with this name is residue —
    // clear it before installing the rebuilt index. dropIndex() tolerates both loaded and
    // unloaded holders and retains the old one's page range for reclaim at the next
    // checkpoint.
    nodeTable->dropIndex(bindData.indexName);
    if (!context.clientContext->isInMemory()) {
        // We currently can't support FSM reclaiming when rolling back checkpoint
        // so we don't use the optimistic allocator here
        auto& pageAllocator = *storageManager->getDataFH()->getPageManager();
        // Checkpoint internal tables.
        onDiskIndex->getInternalTableInfo().docTable->checkpoint(context.clientContext,
            docTableEntry, pageAllocator);
        auto termsTableName = FTSUtils::getTermsTableName(bindData.tableID, bindData.indexName);
        auto termsTableEntry = catalog->getTableCatalogEntry(transaction, termsTableName);
        onDiskIndex->getInternalTableInfo().termsTable->checkpoint(context.clientContext,
            termsTableEntry, pageAllocator);
        auto appearsInTableName =
            FTSUtils::getAppearsInTableName(bindData.tableID, bindData.indexName);
        auto appearsInTableEntry = catalog->getTableCatalogEntry(transaction, appearsInTableName);
        onDiskIndex->getInternalTableInfo().appearsInfoTable->checkpoint(context.clientContext,
            appearsInTableEntry, pageAllocator);
    }
    nodeTable->addIndex(std::move(onDiskIndex));
    transaction->setForceCheckpoint();
    return 0;
}

static std::vector<LogicalType> inferInputTypes(const binder::expression_vector& /*params*/) {
    std::vector<LogicalType> inputTypes;
    inputTypes.push_back(LogicalType::STRING());
    inputTypes.push_back(LogicalType::STRING());
    inputTypes.push_back(LogicalType::LIST(LogicalType::STRING()));
    return inputTypes;
}

function_set InternalCreateFTSFunction::getFunctionSet() {
    function_set functionSet;
    auto func = std::make_unique<TableFunction>(name,
        std::vector{LogicalTypeID::STRING, LogicalTypeID::STRING, LogicalTypeID::LIST});
    func->tableFunc = tableFunc;
    func->bindFunc = bindFunc;
    func->initSharedStateFunc = SimpleTableFunc::initSharedState;
    func->initLocalStateFunc = TableFunction::initEmptyLocalState;
    func->canParallelFunc = [] { return false; };
    func->inferInputTypes = inferInputTypes;
    functionSet.push_back(std::move(func));
    return functionSet;
}

function_set CreateFTSFunction::getFunctionSet() {
    function_set functionSet;
    auto func = std::make_unique<TableFunction>(name,
        std::vector{LogicalTypeID::STRING, LogicalTypeID::STRING, LogicalTypeID::LIST});
    func->tableFunc = TableFunction::emptyTableFunc;
    func->bindFunc = bindFunc;
    func->initSharedStateFunc = SimpleTableFunc::initSharedState;
    func->initLocalStateFunc = TableFunction::initEmptyLocalState;
    func->rewriteFunc = createFTSIndexQuery;
    func->canParallelFunc = [] { return false; };
    func->inferInputTypes = inferInputTypes;
    func->isReadOnly = false;
    functionSet.push_back(std::move(func));
    return functionSet;
}

} // namespace fts_extension
} // namespace lbug
