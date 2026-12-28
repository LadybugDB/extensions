#include "index/float_distance.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "simsimd.h"

namespace lbug {
namespace vector_extension {

static constexpr uint32_t BATCH_SIZE = 4;

#if defined(__GNUC__)
#define LBUG_VECTOR_KERNELS

// A vector has to fit a register: compilers split wider ones into slow code.
struct Register128 {
    using vector_t __attribute__((vector_size(16))) = float;
};
struct Register256 {
    using vector_t __attribute__((vector_size(32))) = float;
};

// Compares one vector with four, so that the cache misses of their values overlap. Adds up in
// several independent sums, because an addition takes several cycles but a new one can start in
// every cycle.
template<typename Register, bool SQUARED_DIFFERENCE>
__attribute__((always_inline)) inline void accumulate(const float* left, const float* const* right,
    uint32_t dimension, double* results) {
    using vector_t = typename Register::vector_t;
    constexpr uint32_t NUM_LANES = sizeof(vector_t) / sizeof(float);
    constexpr uint32_t NUM_SUMS = 2;
    vector_t sums[BATCH_SIZE][NUM_SUMS] = {};
    uint32_t i = 0;
    for (; i + NUM_LANES * NUM_SUMS <= dimension; i += NUM_LANES * NUM_SUMS) {
#pragma GCC unroll 2
        for (auto j = 0u; j < NUM_SUMS; j++) {
            vector_t l;
            std::memcpy(&l, left + i + j * NUM_LANES, sizeof(l));
#pragma GCC unroll 4
            for (auto k = 0u; k < BATCH_SIZE; k++) {
                vector_t r;
                std::memcpy(&r, right[k] + i + j * NUM_LANES, sizeof(r));
                if constexpr (SQUARED_DIFFERENCE) {
                    const vector_t difference = l - r;
                    sums[k][j] += difference * difference;
                } else {
                    sums[k][j] += l * r;
                }
            }
        }
    }
    for (auto k = 0u; k < BATCH_SIZE; k++) {
        const vector_t sum = sums[k][0] + sums[k][1];
        results[k] = 0;
        for (auto j = 0u; j < NUM_LANES; j++) {
            results[k] += sum[j];
        }
        for (auto j = i; j < dimension; j++) {
            if constexpr (SQUARED_DIFFERENCE) {
                results[k] += (left[j] - right[k][j]) * (left[j] - right[k][j]);
            } else {
                results[k] += left[j] * right[k][j];
            }
        }
    }
}

static void dot(const float* left, const float* const* right, uint32_t dimension, double* results) {
    accumulate<Register128, false>(left, right, dimension, results);
}
static void l2Square(const float* left, const float* const* right, uint32_t dimension,
    double* results) {
    accumulate<Register128, true>(left, right, dimension, results);
}
#if defined(__x86_64__)
__attribute__((target("avx2,fma"))) static void dotAVX2(const float* left,
    const float* const* right, uint32_t dimension, double* results) {
    accumulate<Register256, false>(left, right, dimension, results);
}
__attribute__((target("avx2,fma"))) static void l2SquareAVX2(const float* left,
    const float* const* right, uint32_t dimension, double* results) {
    accumulate<Register256, true>(left, right, dimension, results);
}
#endif
#else
static void dot(const float* left, const float* const* right, uint32_t dimension, double* results) {
    for (auto i = 0u; i < BATCH_SIZE; i++) {
        simsimd_dot_f32(left, right[i], dimension, &results[i]);
    }
}
static void l2Square(const float* left, const float* const* right, uint32_t dimension,
    double* results) {
    for (auto i = 0u; i < BATCH_SIZE; i++) {
        simsimd_l2sq_f32(left, right[i], dimension, &results[i]);
    }
}
#endif

using kernel_t = void (*)(const float*, const float* const*, uint32_t, double*);

static kernel_t getKernel(MetricType metric) {
    const auto isDot = metric == MetricType::Cosine || metric == MetricType::DotProduct;
#if defined(LBUG_VECTOR_KERNELS) && defined(__x86_64__)
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) {
        return isDot ? dotAVX2 : l2SquareAVX2;
    }
#endif
    return isDot ? dot : l2Square;
}

static double getDistance(MetricType metric, double kernelResult, const FloatEmbeddingView& left,
    const FloatEmbeddingView& right) {
    switch (metric) {
    case MetricType::Cosine: {
        if (left.inverseNorm == 0 && right.inverseNorm == 0) {
            return 0;
        }
        const auto distance = 1 - kernelResult * left.inverseNorm * right.inverseNorm;
        // A NaN becomes 0, as in SimSIMD.
        return distance > 0 ? distance : 0;
    }
    case MetricType::L2:
        return std::sqrt(kernelResult);
    case MetricType::DotProduct:
    case MetricType::L2_SQUARE:
        return kernelResult;
    default:
        UNREACHABLE_CODE;
    }
}

static const FloatEmbeddingView& asView(const void* embedding) {
    return *static_cast<const FloatEmbeddingView*>(embedding);
}

FloatEmbeddingView FloatDistance::getView(const float* values, uint32_t dimension) {
    const float* const right[BATCH_SIZE] = {values, values, values, values};
    double normSquares[BATCH_SIZE];
    getKernel(MetricType::DotProduct)(values, right, dimension, normSquares);
    auto normSquare = normSquares[0];
    if (std::isinf(normSquare)) {
        // The kernel adds up floats, which overflow for values that a double can still square.
        normSquare = 0;
        for (auto i = 0u; i < dimension; i++) {
            normSquare += static_cast<double>(values[i]) * values[i];
        }
    }
    return {values, normSquare > 0 ? 1 / std::sqrt(normSquare) : 0};
}

metric_func_t FloatDistance::getMetricFunction(MetricType metric) {
    return [batchFunc = getBatchMetricFunction(metric)](const void* left, const void* right,
               uint32_t dimension) {
        double distance = 0;
        batchFunc(left, {&right, 1}, dimension, &distance);
        return distance;
    };
}

// Loads the start of the vectors of the next batch while the current one is compared.
static void prefetchValues([[maybe_unused]] std::span<const void* const> embeddings) {
#if defined(__GNUC__)
    for (auto i = 0u; i < std::min<size_t>(BATCH_SIZE, embeddings.size()); i++) {
        __builtin_prefetch(asView(embeddings[i]).values);
    }
#endif
}

batch_metric_func_t FloatDistance::getBatchMetricFunction(MetricType metric) {
    return [metric, kernel = getKernel(metric)](const void* left,
               std::span<const void* const> right, uint32_t dimension, double* distances) {
        const auto& l = asView(left);
        for (auto i = 0u; i < right.size(); i += BATCH_SIZE) {
            const auto batch = right.subspan(i, std::min<size_t>(BATCH_SIZE, right.size() - i));
            prefetchValues(right.subspan(i + batch.size()));
            // The last vector fills up a small batch: another kernel would round differently.
            const float* values[BATCH_SIZE];
            for (auto j = 0u; j < BATCH_SIZE; j++) {
                values[j] = asView(batch[std::min<size_t>(j, batch.size() - 1)]).values;
            }
            double results[BATCH_SIZE];
            kernel(l.values, values, dimension, results);
            for (auto j = 0u; j < batch.size(); j++) {
                distances[i + j] = getDistance(metric, results[j], l, asView(batch[j]));
            }
        }
    };
}

} // namespace vector_extension
} // namespace lbug
