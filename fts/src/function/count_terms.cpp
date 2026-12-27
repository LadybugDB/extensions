#include "function/count_terms.h"

#include "binder/expression/expression_util.h"
#include "binder/expression/literal_expression.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/string_utils.h"
#include "common/vector/value_vector.h"
#include "function/scalar_function.h"
#include "function/stem.h"
#include "libstemmer.h"
#include "main/client_context.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction.h"

namespace lbug {
namespace fts_extension {

using namespace binder;
using namespace common;
using namespace function;

struct CountTermsBindData final : FunctionBindData {
    std::string stemmer;
    const storage::NodeTable* stopWordsTable;

    CountTermsBindData(LogicalType resultType, std::string stemmer,
        const storage::NodeTable* stopWordsTable)
        : FunctionBindData{std::move(resultType)}, stemmer{std::move(stemmer)},
          stopWordsTable{stopWordsTable} {
        paramTypes.push_back(LogicalType::LIST(LogicalType::LIST(LogicalType::STRING())));
        paramTypes.push_back(LogicalType::STRING());
        paramTypes.push_back(LogicalType::STRING());
    }

    std::unique_ptr<FunctionBindData> copy() const override {
        return std::make_unique<CountTermsBindData>(resultType.copy(), stemmer, stopWordsTable);
    }
};

// Finds the terms of tokens. A few words make up most of a text, so the terms of the tokens seen
// before are kept.
class TermCounter {
    template<typename T>
    using string_map =
        std::unordered_map<std::string, T, StringUtils::string_hash, std::equal_to<>>;

public:
    using term_count = std::pair<const std::string, uint64_t>;

    explicit TermCounter(const CountTermsBindData& bindData)
        : transaction{transaction::Transaction::Get(*bindData.clientContext)},
          stopWordsTable{bindData.stopWordsTable},
          sbStemmer{bindData.stemmer == "none" ? nullptr :
                                                 sb_stemmer_new(bindData.stemmer.c_str(), "UTF_8"),
              sb_stemmer_delete} {}

    void startDocument() {
        for (auto* term : termsInDocument) {
            term->second = 0;
        }
        termsInDocument.clear();
    }

    void add(ValueVector& tokenVector, uint64_t pos) {
        const auto token = tokenVector.getValue<string_t>(pos).getAsStringView();
        auto it = tokens.find(token);
        if (it == tokens.end()) {
            it = tokens.emplace(token, findTerm(tokenVector, pos, token)).first;
        }
        if (auto* term = it->second; term != nullptr && term->second++ == 0) {
            termsInDocument.push_back(term);
        }
    }

    const std::vector<term_count*>& getTermsInDocument() const { return termsInDocument; }

private:
    // Returns nullptr for a stop word.
    term_count* findTerm(ValueVector& tokenVector, uint64_t pos, std::string_view token) {
        offset_t offset = INVALID_OFFSET;
        if (stopWordsTable->lookupPK(transaction, &tokenVector, pos, offset)) {
            return nullptr;
        }
        return &*terms.try_emplace(std::string{stem(token)}, 0).first;
    }

    // The result is valid until the next call.
    std::string_view stem(std::string_view token) const {
        if (!sbStemmer) {
            return token;
        }
        const auto stem = sb_stemmer_stem(sbStemmer.get(),
            reinterpret_cast<const sb_symbol*>(token.data()), token.size());
        return {reinterpret_cast<const char*>(stem),
            static_cast<size_t>(sb_stemmer_length(sbStemmer.get()))};
    }

    transaction::Transaction* transaction;
    const storage::NodeTable* stopWordsTable;
    std::unique_ptr<sb_stemmer, decltype(&sb_stemmer_delete)> sbStemmer;
    string_map<term_count*> tokens;
    // The number of occurrences in the current document.
    string_map<uint64_t> terms;
    std::vector<term_count*> termsInDocument;
};

static void countTerms(const ValueVector& tokensVector, list_entry_t properties,
    TermCounter& termCounter) {
    const auto propertyVector = ListVector::getDataVector(&tokensVector);
    const auto tokenVector = ListVector::getDataVector(propertyVector);
    for (auto i = properties.offset; i < properties.offset + properties.size; i++) {
        if (propertyVector->isNull(i)) {
            continue;
        }
        const auto tokens = propertyVector->getValue<list_entry_t>(i);
        for (auto j = tokens.offset; j < tokens.offset + tokens.size; j++) {
            if (!tokenVector->isNull(j) && tokenVector->getValue<string_t>(j).len > 0) {
                termCounter.add(*tokenVector, j);
            }
        }
    }
}

static void addTerms(ValueVector& result, uint64_t pos,
    const std::vector<TermCounter::term_count*>& terms) {
    const auto entry = ListVector::addList(&result, terms.size());
    result.setValue(pos, entry);
    const auto termCountVector = ListVector::getDataVector(&result);
    const auto termVector = StructVector::getFieldVector(termCountVector, 0);
    const auto countVector = StructVector::getFieldVector(termCountVector, 1);
    for (auto i = 0u; i < terms.size(); i++) {
        StringVector::addString(termVector.get(), entry.offset + i, terms[i]->first);
        countVector->setValue(entry.offset + i, terms[i]->second);
    }
}

static void execFunc(const std::vector<std::shared_ptr<ValueVector>>& params,
    const std::vector<SelectionVector*>& paramSelVectors, ValueVector& result,
    SelectionVector* resultSelVector, void* dataPtr) {
    TermCounter termCounter{*reinterpret_cast<CountTermsBindData*>(dataPtr)};
    const auto& tokensVector = *params[0];
    const auto& tokensSelVector = *paramSelVectors[0];
    result.resetAuxiliaryBuffer();
    for (auto i = 0u; i < resultSelVector->getSelSize(); i++) {
        const auto pos = tokensSelVector[tokensVector.state->isFlat() ? 0 : i];
        termCounter.startDocument();
        if (!tokensVector.isNull(pos)) {
            countTerms(tokensVector, tokensVector.getValue<list_entry_t>(pos), termCounter);
        }
        addTerms(result, (*resultSelVector)[i], termCounter.getTermsInDocument());
    }
}

static const storage::NodeTable* bindStopWordsTable(main::ClientContext& context,
    const std::string& tableName) {
    const auto entry = catalog::Catalog::Get(context)->getTableCatalogEntry(
        transaction::Transaction::Get(context), tableName);
    if (entry->getType() != catalog::CatalogEntryType::NODE_TABLE_ENTRY ||
        entry->constCast<catalog::NodeTableCatalogEntry>()
                .getPrimaryKeyDefinition()
                .getType()
                .getLogicalTypeID() != LogicalTypeID::STRING) {
        throw BinderException{
            std::format("Table {} is not a node table with a STRING primary key.", tableName)};
    }
    return storage::StorageManager::Get(context)
        ->getTable(entry->getTableID())
        ->ptrCast<storage::NodeTable>();
}

static std::unique_ptr<FunctionBindData> bindFunc(const ScalarBindFuncInput& input) {
    const auto stemmer = ExpressionUtil::getLiteralValue<std::string>(*input.arguments[1]);
    const auto stopWordsTable = ExpressionUtil::getLiteralValue<std::string>(*input.arguments[2]);
    StemFunction::validateStemmer(stemmer);
    std::vector<StructField> fields;
    fields.emplace_back(CountTermsFunction::TERM_FIELD_NAME, LogicalType::STRING());
    fields.emplace_back(CountTermsFunction::TERM_FREQUENCY_FIELD_NAME, LogicalType::UINT64());
    return std::make_unique<CountTermsBindData>(
        LogicalType::LIST(LogicalType::STRUCT(std::move(fields))), stemmer,
        bindStopWordsTable(*input.context, stopWordsTable));
}

function_set CountTermsFunction::getFunctionSet() {
    function_set result;
    auto function = std::make_unique<ScalarFunction>(name,
        std::vector<LogicalTypeID>{LogicalTypeID::LIST, LogicalTypeID::STRING,
            LogicalTypeID::STRING},
        LogicalTypeID::LIST, execFunc);
    function->bindFunc = bindFunc;
    result.push_back(std::move(function));
    return result;
}

} // namespace fts_extension
} // namespace lbug
