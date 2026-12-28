#pragma once

#include <mutex>
#include <unordered_map>

#include "function/fts_config.h"
#include "index/doc_batch.h"
#include "index/fts_internal_table_info.h"
#include "storage/index/index.h"

namespace lbug {
namespace fts_extension {

struct FTSInsertState;
struct FTSDeleteState;
struct TermInfo;

struct FTSStatsDelta {
    int64_t numDocs = 0;
    double totalDocLen = 0;
    common::offset_t numCheckpointedNodes = 0;
};

struct FTSStatsState {
    mutable std::mutex mtx;
    common::idx_t numDocs;
    double avgDocLen;
    common::offset_t numCheckpointedNodes;
    std::unordered_map<common::transaction_t, FTSStatsDelta> deltas;

    FTSStatsState(common::idx_t numDocs, double avgDocLen, common::offset_t numCheckpointedNodes)
        : numDocs{numDocs}, avgDocLen{avgDocLen}, numCheckpointedNodes{numCheckpointedNodes} {}
};

struct FTSStorageInfo final : storage::IndexStorageInfo {
    std::shared_ptr<FTSStatsState> stats;

    FTSStorageInfo(common::idx_t numDocs, double avgDocLen, common::offset_t numCheckpointedNodes)
        : stats{std::make_shared<FTSStatsState>(numDocs, avgDocLen, numCheckpointedNodes)} {}

    std::shared_ptr<common::BufferWriter> serialize() const override;

    static std::unique_ptr<IndexStorageInfo> deserialize(
        std::unique_ptr<common::BufferReader> reader);
};

class FTSIndex final : public storage::Index {
public:
    FTSIndex(storage::IndexInfo indexInfo, std::unique_ptr<storage::IndexStorageInfo> storageInfo,
        FTSConfig ftsConfig, main::ClientContext* context);

    static std::unique_ptr<Index> load(main::ClientContext* context,
        storage::StorageManager* storageManager, storage::IndexInfo indexInfo,
        std::span<uint8_t> storageInfoBuffer);

    std::unique_ptr<InsertState> initInsertState(main::ClientContext*,
        storage::visible_func isVisible) override;

    void insert(transaction::Transaction* transaction, const common::ValueVector& nodeIDVector,
        const std::vector<common::ValueVector*>& indexVectors, InsertState& insertState) override;

    std::unique_ptr<UpdateState> initUpdateState(main::ClientContext* context,
        common::column_id_t columnID, storage::visible_func isVisible) override;

    void update(transaction::Transaction* transaction, const common::ValueVector& nodeIDVector,
        common::ValueVector& propertyVector, UpdateState& updateState) override;

    std::unique_ptr<DeleteState> initDeleteState(const transaction::Transaction* transaction,
        storage::MemoryManager* mm, storage::visible_func isVisible) override;

    void delete_(transaction::Transaction* transaction, const common::ValueVector& nodeIDVector,
        DeleteState& deleteState) override;

    void finalize(main::ClientContext* context) override;

    std::pair<common::idx_t, double> getStats(const transaction::Transaction* transaction) const;
    // Rows below this offset are in the index; COPY appends rows past it and indexes them in
    // finalize().
    common::offset_t getNumIndexedNodes(const transaction::Transaction* transaction) const;
    void checkpoint(main::ClientContext*, storage::PageAllocator& pageAllocator,
        storage::ShadowFile& shadowFile) override;

    static storage::IndexType getIndexType() {
        static const storage::IndexType FTS_INDEX_TYPE{"FTS",
            storage::IndexConstraintType::SECONDARY_NON_UNIQUE,
            storage::IndexDefinitionType::EXTENSION, load};
        return FTS_INDEX_TYPE;
    }
    FTSInternalTableInfo& getInternalTableInfo() { return internalTableInfo; }

private:
    common::nodeID_t insertToDocTable(transaction::Transaction* transaction,
        FTSInsertState& ftsInsertState, common::nodeID_t insertedNodeID, uint64_t docLen) const;

    // Empties the batch.
    void insertBatch(transaction::Transaction* transaction, DocBatch& batch,
        FTSInsertState& ftsInsertState);

    void insertToTermsTable(transaction::Transaction* transaction,
        std::unordered_map<std::string, DocBatch::Term>& terms,
        FTSInsertState& ftsInsertState) const;

    void insertToAppearsInTable(transaction::Transaction* transaction,
        const std::vector<DocBatch::TermFrequency>& terms, FTSInsertState& ftsInsertState,
        common::nodeID_t docID, common::table_id_t termsTableID) const;

    bool containsDoc(transaction::Transaction* transaction, FTSDeleteState& deleteState,
        common::nodeID_t nodeID) const;

    common::nodeID_t deleteFromDocTable(transaction::Transaction* transaction,
        FTSDeleteState& deleteState, common::nodeID_t deletedNodeID, uint64_t& deletedDocLen) const;

    void deleteFromTermsTable(transaction::Transaction* transaction,
        std::unordered_map<std::string, TermInfo>& tfCollection,
        FTSDeleteState& ftsDeleteState) const;

    void deleteFromAppearsInTable(transaction::Transaction* transaction,
        FTSDeleteState& ftsDeleteState, common::nodeID_t docID) const;

    void updateStats(transaction::Transaction* transaction, int64_t numDocs, double totalDocLen,
        common::offset_t numCheckpointedNodes);

private:
    FTSInternalTableInfo internalTableInfo;
    FTSConfig config;
};

} // namespace fts_extension
} // namespace lbug
