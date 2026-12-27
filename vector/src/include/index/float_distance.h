#pragma once

#include "index/hnsw_index_utils.h"

namespace lbug {
namespace vector_extension {

// A float vector that is compared many times.
struct FloatEmbeddingView {
    const float* values;
    // 0 if the vector has no direction.
    double inverseNorm;
};

struct FloatDistance {
    static FloatEmbeddingView getView(const float* values, uint32_t dimension);

    // The returned functions take FloatEmbeddingViews.
    static metric_func_t getMetricFunction(MetricType metric);
    static batch_metric_func_t getBatchMetricFunction(MetricType metric);
};

} // namespace vector_extension
} // namespace lbug
