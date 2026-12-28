#include <array>
#include <cmath>
#include <limits>
#include <random>
#include <vector>

#include "gtest/gtest.h"
// The kernels are internal, and a CPU only ever picks one of them.
#include "../src/index/float_distance.cpp"

using namespace lbug::vector_extension;

namespace lbug {
namespace testing {

using vector_t = std::vector<float>;

static constexpr std::array METRICS = {MetricType::Cosine, MetricType::L2, MetricType::L2_SQUARE,
    MetricType::DotProduct};
static constexpr uint32_t MAX_DIMENSION = 67;
static constexpr double TOLERANCE = 1e-5;

static vector_t randomVector(uint32_t dimension) {
    static std::mt19937 generator{42};
    std::uniform_real_distribution<float> distribution{-1, 1};
    vector_t result(dimension);
    for (auto& value : result) {
        value = distribution(generator);
    }
    return result;
}

static double expectedDot(const vector_t& left, const vector_t& right) {
    double result = 0;
    for (auto i = 0u; i < left.size(); i++) {
        result += static_cast<double>(left[i]) * right[i];
    }
    return result;
}

static double expectedL2Square(const vector_t& left, const vector_t& right) {
    double result = 0;
    for (auto i = 0u; i < left.size(); i++) {
        const auto difference = static_cast<double>(left[i]) - right[i];
        result += difference * difference;
    }
    return result;
}

static double expectedDistance(MetricType metric, const vector_t& left, const vector_t& right) {
    switch (metric) {
    case MetricType::Cosine:
        return 1 - expectedDot(left, right) /
                       std::sqrt(expectedDot(left, left) * expectedDot(right, right));
    case MetricType::L2:
        return std::sqrt(expectedL2Square(left, right));
    case MetricType::L2_SQUARE:
        return expectedL2Square(left, right);
    default:
        return expectedDot(left, right);
    }
}

static FloatEmbeddingView getView(const vector_t& vector) {
    return FloatDistance::getView(vector.data(), vector.size());
}

static double distanceOf(MetricType metric, const vector_t& left, const vector_t& right) {
    const auto leftView = getView(left);
    const auto rightView = getView(right);
    return FloatDistance::getMetricFunction(metric)(&leftView, &rightView, left.size());
}

static void checkKernels(kernel_t dotKernel, kernel_t l2SquareKernel) {
    for (auto dimension = 1u; dimension <= MAX_DIMENSION; dimension++) {
        const auto left = randomVector(dimension);
        std::array<vector_t, BATCH_SIZE> right;
        const float* values[BATCH_SIZE];
        for (auto i = 0u; i < BATCH_SIZE; i++) {
            right[i] = randomVector(dimension);
            values[i] = right[i].data();
        }
        double dots[BATCH_SIZE];
        double l2Squares[BATCH_SIZE];
        dotKernel(left.data(), values, dimension, dots);
        l2SquareKernel(left.data(), values, dimension, l2Squares);
        for (auto i = 0u; i < BATCH_SIZE; i++) {
            EXPECT_NEAR(dots[i], expectedDot(left, right[i]), TOLERANCE) << dimension;
            EXPECT_NEAR(l2Squares[i], expectedL2Square(left, right[i]), TOLERANCE) << dimension;
        }
    }
}

TEST(FloatDistanceTest, DefaultKernels) {
    checkKernels(dot, l2Square);
}

#if defined(LBUG_VECTOR_KERNELS) && defined(__x86_64__)
TEST(FloatDistanceTest, AVX2Kernels) {
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("fma")) {
        GTEST_SKIP() << "The CPU has no AVX2 or FMA.";
    }
    checkKernels(dotAVX2, l2SquareAVX2);
}
#endif

TEST(FloatDistanceTest, BatchesOfAllSizes) {
    constexpr uint32_t dimension = 19;
    const auto left = randomVector(dimension);
    const auto leftView = getView(left);
    std::vector<vector_t> right;
    for (auto i = 0u; i < 2 * BATCH_SIZE + 1; i++) {
        right.push_back(randomVector(dimension));
    }
    std::vector<FloatEmbeddingView> views;
    for (const auto& vector : right) {
        views.push_back(getView(vector));
    }
    std::vector<const void*> embeddings;
    for (const auto& view : views) {
        embeddings.push_back(&view);
    }
    for (const auto metric : METRICS) {
        for (auto size = 0u; size <= right.size(); size++) {
            constexpr double UNTOUCHED = -100;
            std::vector<double> distances(right.size() + 1, UNTOUCHED);
            FloatDistance::getBatchMetricFunction(
                metric)(&leftView, {embeddings.data(), size}, dimension, distances.data());
            for (auto i = 0u; i < size; i++) {
                EXPECT_NEAR(distances[i], expectedDistance(metric, left, right[i]), TOLERANCE);
                EXPECT_EQ(distances[i], distanceOf(metric, left, right[i]));
            }
            EXPECT_EQ(distances[size], UNTOUCHED);
        }
    }
}

TEST(FloatDistanceTest, CosineOfSpecialVectors) {
    const vector_t zero(5, 0);
    const vector_t ones(5, 1);
    const vector_t nan(5, std::numeric_limits<float>::quiet_NaN());
    EXPECT_EQ(distanceOf(MetricType::Cosine, zero, zero), 0);
    EXPECT_EQ(distanceOf(MetricType::Cosine, zero, ones), 1);
    EXPECT_EQ(distanceOf(MetricType::Cosine, ones, zero), 1);
    EXPECT_GE(distanceOf(MetricType::Cosine, ones, ones), 0);
    EXPECT_NEAR(distanceOf(MetricType::Cosine, ones, ones), 0, TOLERANCE);
    // As in SimSIMD.
    EXPECT_EQ(distanceOf(MetricType::Cosine, ones, nan), 0);
}

TEST(FloatDistanceTest, CosineOfVectorsWithLargeValues) {
    constexpr float LARGE = 1e20f;
    const vector_t zero(18, 0);
    vector_t large = zero;
    large[0] = LARGE;
    vector_t orthogonal = zero;
    orthogonal[17] = LARGE;
    vector_t parallel = zero;
    parallel[0] = 1;
    vector_t diagonal = parallel;
    diagonal[17] = 1;
    EXPECT_EQ(distanceOf(MetricType::Cosine, large, large), 0);
    EXPECT_EQ(distanceOf(MetricType::Cosine, large, zero), 1);
    EXPECT_EQ(distanceOf(MetricType::Cosine, large, orthogonal), 1);
    EXPECT_NEAR(distanceOf(MetricType::Cosine, large, parallel), 0, TOLERANCE);
    EXPECT_NEAR(distanceOf(MetricType::Cosine, large, diagonal), 1 - 1 / std::sqrt(2), TOLERANCE);
}

} // namespace testing
} // namespace lbug
