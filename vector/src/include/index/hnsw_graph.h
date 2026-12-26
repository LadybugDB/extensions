#pragma once

#include <array>
#include <bitset>
#include <cmath>
#include <format>
#include <memory>
#include <unordered_map>

#include "common/data_chunk/data_chunk.h"
#include "index/float_distance.h"
#include "index/hnsw_index_utils.h"
#include "processor/operator/base_partitioner_shared_state.h"
#include "storage/buffer_manager/memory_manager.h"
#include "storage/local_cached_column.h"
#include "transaction/transaction.h"

namespace lbug {
namespace storage {
struct NodeTableScanState;
}
namespace main {
class ClientContext;
}
namespace vector_extension {

struct EmbeddingColumnInfo {
    explicit EmbeddingColumnInfo(common::ArrayTypeInfo typeInfo) : typeInfo{std::move(typeInfo)} {}

    common::length_t getDimension() const { return typeInfo.getNumElements(); }

    common::ArrayTypeInfo typeInfo;
};

struct EmbeddingHandle;

// This class is responsible for managing the lifetimes of retrieved embeddings
struct GetEmbeddingsScanState {
    GetEmbeddingsScanState() = default;
    virtual ~GetEmbeddingsScanState() = default;
    DELETE_BOTH_COPY(GetEmbeddingsScanState);
    DEFAULT_BOTH_MOVE(GetEmbeddingsScanState);

    virtual void* getEmbeddingPtr(const EmbeddingHandle& handle) = 0;

    // addEmbedding() is called when an embedding handle is allocated
    virtual void addEmbedding(const EmbeddingHandle& handle) = 0;

    // reclaimEmbedding() is called when an embedding handle does out of scope
    // and should reclaim any resources allocated for the embedding
    virtual void reclaimEmbedding(const EmbeddingHandle& handle) = 0;

    template<class TARGET>
    TARGET& cast() {
        return common::dynamic_cast_checked<TARGET&>(*this);
    }
};

struct EmbeddingHandle {
    explicit EmbeddingHandle(common::offset_t offset,
        GetEmbeddingsScanState* lifetimeManager = nullptr);
    ~EmbeddingHandle();
    DELETE_BOTH_COPY(EmbeddingHandle);
    EmbeddingHandle(EmbeddingHandle&&) noexcept;
    EmbeddingHandle& operator=(EmbeddingHandle&&) noexcept;

    void* getPtr() const { return isNull() ? nullptr : lifetimeManager->getEmbeddingPtr(*this); }
    bool isNull() const { return offsetInData == common::INVALID_OFFSET; }
    static std::vector<const void*> getPtrs(std::span<const EmbeddingHandle> embeddings);
    static EmbeddingHandle createNullHandle() { return EmbeddingHandle{common::INVALID_OFFSET}; }

    common::offset_t offsetInData;
    GetEmbeddingsScanState* lifetimeManager;
};

class HNSWIndexEmbeddings {
public:
    virtual ~HNSWIndexEmbeddings() = default;
    explicit HNSWIndexEmbeddings(common::ArrayTypeInfo typeInfo) : info{std::move(typeInfo)} {}

    virtual EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const = 0;
    virtual std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const = 0;
    // Computes the distances between an embedding and those at the offsets, which must not be NULL.
    virtual void computeDistances(const EmbeddingHandle& embedding,
        std::span<const common::offset_t> offsets, const batch_metric_func_t& metricFunc,
        GetEmbeddingsScanState& scanState, double* distances) const;

    // Asks the CPU to load an embedding that is compared soon.
    virtual void prefetch(common::offset_t) const {}

    common::length_t getDimension() const { return info.getDimension(); }
    virtual metric_func_t getMetricFunction(MetricType metric) const;
    virtual batch_metric_func_t getBatchMetricFunction(MetricType metric) const;
    virtual std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const = 0;

protected:
    EmbeddingColumnInfo info;
};

class InMemEmbeddings final : public HNSWIndexEmbeddings {
public:
    InMemEmbeddings(transaction::Transaction* transaction, common::ArrayTypeInfo typeInfo,
        common::table_id_t tableID, common::column_id_t columnID);

    metric_func_t getMetricFunction(MetricType metric) const override;
    batch_metric_func_t getBatchMetricFunction(MetricType metric) const override;

    EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const override;
    std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const override;
    void computeDistances(const EmbeddingHandle& embedding,
        std::span<const common::offset_t> offsets, const batch_metric_func_t& metricFunc,
        GetEmbeddingsScanState& scanState, double* distances) const override;

    std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const override;

private:
    bool hasFloatViews() const {
        return info.typeInfo.getChildType().getLogicalTypeID() == common::LogicalTypeID::FLOAT;
    }
    void initFloatViews();

private:
    storage::CachedColumn* data;
    // One per row if the vectors consist of floats. NULL vectors have no values.
    std::vector<FloatEmbeddingView> floatViews;
};

class QuantizedInMemEmbeddings final : public HNSWIndexEmbeddings {
public:
    QuantizedInMemEmbeddings(const main::ClientContext* context, common::ArrayTypeInfo typeInfo,
        storage::NodeTable& table, common::column_id_t columnID, QuantizationType quantization,
        MetricType metric);

    EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const override;
    std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const override;
    void computeDistances(const EmbeddingHandle& embedding,
        std::span<const common::offset_t> offsets, const batch_metric_func_t& metricFunc,
        GetEmbeddingsScanState& scanState, double* distances) const override;
    std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const override;

    metric_func_t getMetricFunction(MetricType metric) const override;

private:
    QuantizationType quantization;
    uint64_t strideBytes;
    std::vector<uint8_t> nullMask;
    std::unique_ptr<storage::MemoryBuffer> payloadBuffer;
    uint8_t* payloadDataPtr;
    std::vector<float> scales;
    std::vector<float> normSqs;
    std::vector<QuantizedEmbeddingView> views;
};

class CachedQuantizedColumn final : public transaction::LocalCacheObject {
public:
    static std::string getKey(common::table_id_t quantizedTableID) {
        return std::format("quantized-{}", quantizedTableID);
    }

    CachedQuantizedColumn(const main::ClientContext* context, common::ArrayTypeInfo typeInfo,
        storage::NodeTable& sourceTable, storage::NodeTable& quantizedTable,
        common::column_id_t sourceColumnID, QuantizationType quantization, MetricType metric,
        common::offset_t numNodes);
    DELETE_BOTH_COPY(CachedQuantizedColumn);

    bool isNull(common::offset_t offset) const { return nullMask[offset] != 0; }
    void prefetch(common::offset_t offset) const;
    const QuantizedEmbeddingView* getViews() const { return views.data(); }
    common::offset_t getNumNodes() const { return nullMask.size(); }

private:
    void setQuantizedRecord(common::offset_t offset, uint8_t valid, float scale, float normSq,
        const uint8_t* payload);

    common::ArrayTypeInfo typeInfo;
    uint64_t strideBytes;
    uint64_t payloadBytes;
    std::vector<uint8_t> nullMask;
    std::unique_ptr<storage::MemoryBuffer> payloadBuffer;
    uint8_t* payloadDataPtr;
    std::vector<float> scales;
    std::vector<float> normSqs;
    std::vector<QuantizedEmbeddingView> views;
};

class CachedQuantizedEmbeddings final : public HNSWIndexEmbeddings {
public:
    CachedQuantizedEmbeddings(common::ArrayTypeInfo typeInfo, storage::NodeTable& sourceTable,
        std::shared_ptr<CachedQuantizedColumn> cachedColumn, QuantizationType quantization);

    EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const override;
    std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const override;
    std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const override;
    metric_func_t getMetricFunction(MetricType metric) const override;
    void prefetch(common::offset_t offset) const override;

private:
    QuantizationType quantization;
    storage::NodeTable& nodeTable;
    std::shared_ptr<CachedQuantizedColumn> cachedColumn;
};

class TableBackedQuantizedEmbeddings final : public HNSWIndexEmbeddings {
public:
    TableBackedQuantizedEmbeddings(const main::ClientContext* context,
        common::ArrayTypeInfo typeInfo, storage::NodeTable& sourceTable,
        common::column_id_t sourceColumnID, storage::NodeTable& quantizedTable,
        QuantizationType quantization, MetricType metric, common::offset_t numNodes);

    EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const override;
    std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const override;
    std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const override;
    metric_func_t getMetricFunction(MetricType metric) const override;

    void rebuild(const main::ClientContext* context) const;
    void writeEmbedding(transaction::Transaction* transaction, common::offset_t offset,
        const EmbeddingHandle& embedding) const;

private:
    void writeQuantizedRecord(transaction::Transaction* transaction, common::offset_t offset,
        uint8_t valid, float scale, float normSq, const uint8_t* payload) const;

    QuantizationType quantization;
    MetricType metric;
    storage::NodeTable& sourceTable;
    common::column_id_t sourceColumnID;
    storage::NodeTable& quantizedTable;
    transaction::Transaction* defaultTransaction;
    common::offset_t numNodes;
    uint64_t strideBytes;
};

class OnDiskEmbeddingScanState final : public GetEmbeddingsScanState {
public:
    OnDiskEmbeddingScanState(transaction::Transaction* transaction, storage::MemoryManager* mm,
        storage::NodeTable& nodeTable, common::column_id_t columnID, common::offset_t embeddingDim);

    void* getEmbeddingPtr(const EmbeddingHandle& handle) override;
    void addEmbedding(const EmbeddingHandle& handle) override;
    void reclaimEmbedding(const EmbeddingHandle& handle) override;

    transaction::Transaction* getTransaction() const { return transaction; }
    storage::NodeTableScanState& getScanState() { return *scanState; }
    storage::NodeTableScanState& getCommittedScanState(common::node_group_idx_t nodeGroupIdx);
    common::DataChunk& getScanChunk() { return scanChunk; }

private:
    // A scan state describes every segment of the column in its node group, which can take a few
    // megabytes for long vectors.
    static constexpr uint64_t NUM_COMMITTED_SCAN_STATES = 64;

    transaction::Transaction* transaction;
    storage::NodeTable& nodeTable;
    common::column_id_t columnID;
    std::unique_ptr<storage::NodeTableScanState> scanState;
    // The neighbours in the graph are spread over the node groups, and initializing a scan state
    // takes much longer than a lookup. The state of a node group is kept at its index modulo the
    // size.
    std::array<std::unique_ptr<storage::NodeTableScanState>, NUM_COMMITTED_SCAN_STATES>
        committedScanStates;
    common::DataChunk scanChunk;

    // Used for managing used space in the output list data vector
    std::stack<common::offset_t> usedEmbeddingOffsets;
    std::bitset<common::DEFAULT_VECTOR_CAPACITY> allocatedOffsets;

    common::offset_t embeddingDim;
};

class OnDiskEmbeddings final : public HNSWIndexEmbeddings {
public:
    OnDiskEmbeddings(transaction::Transaction* transaction, storage::MemoryManager* mm,
        common::ArrayTypeInfo typeInfo, storage::NodeTable& nodeTable,
        common::column_id_t columnID);

    EmbeddingHandle getEmbedding(common::offset_t offset,
        GetEmbeddingsScanState& scanState) const override;
    std::vector<EmbeddingHandle> getEmbeddings(std::span<const common::offset_t> offset,
        GetEmbeddingsScanState& scanState) const override;
    std::unique_ptr<GetEmbeddingsScanState> constructScanState(
        transaction::Transaction* transaction = nullptr) const override;

private:
    transaction::Transaction* transaction;

    storage::MemoryManager* mm;
    storage::NodeTable& nodeTable;
    common::column_id_t columnID;
};

struct NodeWithDistance {
    common::offset_t nodeOffset;
    double_t distance;

    NodeWithDistance()
        : nodeOffset{common::INVALID_OFFSET}, distance{std::numeric_limits<double_t>::max()} {}
    NodeWithDistance(common::offset_t nodeOffset, double_t distance)
        : nodeOffset{nodeOffset}, distance{distance} {}
};

template<typename T, typename ReferenceType>
concept OffsetRangeLookup = requires(T t, common::offset_t offset) {
    { t.at(offset) } -> std::convertible_to<ReferenceType>;
    { t.getInvalidOffset() } -> std::convertible_to<common::offset_t>;
};

/**
 * @brief Utility class that allows iteration using range-based for loops. Instantiations of this
 * class just need to provide a class that performs the lookup based on the current offset
 *
 * @tparam ReferenceType the return type of the lookup
 * @tparam Lookup the class that contains the lookup operation at(offset)
 */
template<typename ReferenceType, OffsetRangeLookup<ReferenceType> Lookup>
struct CompressedOffsetSpan {
    struct Iterator {
        bool operator==(const Iterator& o) const { return !(*this != o); }
        bool operator!=(const Iterator& o) const { return offset != o.offset; }
        ReferenceType operator*() const {
            auto val = lookup.at(offset);
            return val == lookup.getInvalidOffset() ? common::INVALID_OFFSET : val;
        }
        void operator++() { ++offset; }

        const Lookup& lookup;
        common::offset_t offset;
    };

    Iterator begin() const { return Iterator{lookup, startOffset}; }
    Iterator end() const { return Iterator{lookup, endOffset}; }

    const Lookup& lookup;
    common::offset_t startOffset;
    common::offset_t endOffset;
};

struct CompressedOffsetsView {
    virtual ~CompressedOffsetsView() = default;

    virtual common::offset_t getNodeOffsetAtomic(common::offset_t csrOffset) const = 0;
    // Stops at the first invalid offset.
    virtual void getNodeOffsets(common::offset_t startCSROffset, common::offset_t numOffsets,
        std::vector<common::offset_t>& nodeOffsets) const = 0;
    virtual void setNodeOffsetAtomic(common::offset_t csrOffset, common::offset_t nodeID) = 0;
    common::offset_t at(common::offset_t offset) const { return getNodeOffsetAtomic(offset); };

    // In the current implementation, race conditions can result in dstNode entries being skipped
    // during insertion. Skipped entries will be marked with this value
    virtual common::offset_t getInvalidOffset() const = 0;
};

using compressed_offsets_t = CompressedOffsetSpan<common::offset_t, const CompressedOffsetsView&>;
class CompressedNodeOffsetBuffer {
public:
    CompressedNodeOffsetBuffer(storage::MemoryManager* mm, common::offset_t numNodes,
        common::length_t maxDegree);

    compressed_offsets_t getNeighbors(common::offset_t nodeOffset, common::offset_t maxDegree,
        common::offset_t numNbrs) const;

    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const function.
    void setNodeOffset(common::offset_t csrOffset, common::offset_t nodeOffset) {
        view->setNodeOffsetAtomic(csrOffset, nodeOffset);
    }
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const function.
    void setNodeOffsetToInvalid(common::offset_t csrOffset) {
        setNodeOffset(csrOffset, view->getInvalidOffset());
    }
    common::offset_t getNodeOffset(common::offset_t csrOffset) const {
        return view->getNodeOffsetAtomic(csrOffset);
    }

    void getNodeOffsets(common::offset_t startCSROffset, common::offset_t numOffsets,
        std::vector<common::offset_t>& nodeOffsets) const {
        view->getNodeOffsets(startCSROffset, numOffsets, nodeOffsets);
    }

private:
    std::unique_ptr<storage::MemoryBuffer> buffer;
    std::unique_ptr<CompressedOffsetsView> view;
};

struct NodeToHNSWGraphOffsetMap {
    explicit NodeToHNSWGraphOffsetMap(common::offset_t numNodesInTable)
        : numNodesInGraph(numNodesInTable), numNodesInTable(numNodesInTable) {};
    NodeToHNSWGraphOffsetMap(common::offset_t numNodesInTable,
        const common::NullMask* selectedNodes);

    common::offset_t getNumNodesInGraph() const { return numNodesInGraph; }
    common::offset_t nodeToGraphOffset(common::offset_t nodeOffset, bool exactMatch = true) const;
    common::offset_t graphToNodeOffset(common::offset_t graphOffset) const;
    bool isTrivialMapping() const { return graphToNodeMap == nullptr; }

    common::offset_t numNodesInGraph;
    common::offset_t numNodesInTable;
    std::unique_ptr<common::offset_t[]> graphToNodeMap;
};

class InMemHNSWGraph {
public:
    InMemHNSWGraph(storage::MemoryManager* mm, common::offset_t numNodes,
        common::length_t maxDegree);

    compressed_offsets_t getNeighbors(common::offset_t nodeOffset) const {
        const auto numNbrs = getCSRLength(nodeOffset);
        DASSERT(numNbrs <= maxDegree);
        DASSERT(nodeOffset < numNodes);
        return dstNodes.getNeighbors(nodeOffset, maxDegree, numNbrs);
    }

    void getNeighbors(common::offset_t nodeOffset, std::vector<common::offset_t>& neighbors) const {
        dstNodes.getNodeOffsets(nodeOffset * maxDegree, getCSRLength(nodeOffset), neighbors);
    }

    common::length_t getMaxDegree() const { return maxDegree; }

    uint16_t getCSRLength(common::offset_t nodeOffset) const {
        DASSERT(nodeOffset < numNodes);
        const auto val = csrLengths[nodeOffset].load();
        DASSERT(val <= maxDegree);
        return val;
    }
    // NOLINTNEXTLINE(readability-make-member-function-const): Semantically non-const function.
    void setCSRLength(common::offset_t nodeOffset, uint16_t length) {
        DASSERT(nodeOffset < numNodes);
        DASSERT(length <= maxDegree);
        csrLengths[nodeOffset].store(length);
    }
    // Note: when the incremented csr length hits maxDegree, this function will block until there is
    // a shrink happening.
    uint16_t incrementCSRLength(common::offset_t nodeOffset) {
        DASSERT(nodeOffset < numNodes);
        while (true) {
            auto val = csrLengths[nodeOffset].load();
            if (val < maxDegree && csrLengths[nodeOffset].compare_exchange_strong(val, val + 1)) {
                return val;
            }
        }
    }
    void setDstNode(common::offset_t csrOffset, common::offset_t dstNode) {
        DASSERT(csrOffset < numNodes * maxDegree);
        dstNodes.setNodeOffset(csrOffset, dstNode);
    }

    void setDstNodeInvalid(common::offset_t csrOffset) {
        dstNodes.setNodeOffsetToInvalid(csrOffset);
    }

private:
    void resetCSRLengthAndDstNodes();

    common::offset_t getDstNode(common::offset_t csrOffset) const {
        return dstNodes.getNodeOffset(csrOffset);
    }

private:
    common::offset_t numNodes;
    std::unique_ptr<storage::MemoryBuffer> csrLengthBuffer;
    std::atomic<uint16_t>* csrLengths;
    CompressedNodeOffsetBuffer dstNodes;
    // Max allowed degree of a node in the graph before shrinking.
    common::length_t maxDegree;
};

} // namespace vector_extension
} // namespace lbug
