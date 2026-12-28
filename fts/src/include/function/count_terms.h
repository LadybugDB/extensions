#pragma once

#include "function/function.h"

namespace lbug {
namespace fts_extension {

// Used by CREATE_FTS_INDEX. _COUNT_TERMS(tokens, stemmer, stopWordsTable) returns the distinct
// terms of a document and how often each occurs. tokens has one list of tokens per property.
struct CountTermsFunction {
    static constexpr const char* name = "_COUNT_TERMS";
    static constexpr const char* TERM_FIELD_NAME = "term";
    static constexpr const char* TERM_FREQUENCY_FIELD_NAME = "tf";

    static function::function_set getFunctionSet();
};

} // namespace fts_extension
} // namespace lbug
