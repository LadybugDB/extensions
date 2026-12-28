#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "common/types/types.h"

namespace lbug {
namespace fts_extension {

struct DocInfo;

// Documents to insert together, so that a term they share is looked up and updated once.
struct DocBatch {
    struct Term {
        uint64_t numDocs = 0;
        common::offset_t offset = common::INVALID_OFFSET;
    };
    struct TermFrequency {
        const Term* term;
        uint64_t tf;
    };
    struct Doc {
        common::nodeID_t nodeID;
        uint64_t len;
        std::vector<TermFrequency> terms;
    };

    std::unordered_map<std::string, Term> terms;
    std::vector<Doc> docs;
    // The approximate size of the batch, which is not part of the buffer pool.
    uint64_t numBytes = 0;
    common::offset_t numIndexedNodes = 0;

    void add(common::nodeID_t nodeID, const DocInfo& docInfo);

    bool isFull() const {
        static constexpr uint64_t MAX_NUM_BYTES = 32 * 1024 * 1024;
        return numBytes >= MAX_NUM_BYTES;
    }
};

} // namespace fts_extension
} // namespace lbug
