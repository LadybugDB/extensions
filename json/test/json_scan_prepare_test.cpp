#include <algorithm>
#include <fstream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "graph_test/base_graph_test.h"
#include "test_helper/test_helper.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// The JSON reader allocates 32MB scan buffers, which does not fit in the default test
// buffer pool (the e2e json tests likewise raise the pool to 512MB via -BUFFER_POOL_SIZE).
class JsonScanPrepareTest : public BaseGraphTest {
public:
    std::string getInputDir() override {
        return TestHelper::appendLbugRootPath("dataset/tinysnb/");
    }

    void SetUp() override {
        BaseGraphTest::SetUp();
        systemConfig->bufferPoolSize = 512000000;
        createDBAndConn();
    }
};

// Regression test for https://github.com/LadybugDB/extensions/issues/153 (json half): a JSON
// scan in a reused physical plan returned every row the first time and no rows afterwards.
// Re-executing a prepared (or otherwise cached) `LOAD FROM ... (file_format = 'json')`
// query reused the exhausted reader because JSONScanSharedState inherited the no-op
// TableFuncSharedState::resetState, which TableFunctionCall::prepareForReuse() calls on the
// cached-plan fast path.
TEST_F(JsonScanPrepareTest, JsonScanRepeatedPreparedExecution153) {
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/json/build/libjson.lbug_extension")))
                    ->isSuccess());
#endif
    const auto jsonPath = TestHelper::getTempDir("jsonscan153") + "/scan.json";
    {
        std::ofstream out(jsonPath);
        out << "{\"id\": 1}\n{\"id\": 2}\n{\"id\": 3}\n";
    }
    const auto query = std::format("LOAD FROM '{}' WHERE id >= $x RETURN id", jsonPath);
    auto makeParams = [](int64_t x) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["x"] = std::make_unique<Value>(x);
        return params;
    };
    auto prepared = conn->prepareWithParams(query, makeParams(0));
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    const std::vector<std::string> expected{"1", "2", "3"};
    for (auto i = 0; i < 3; i++) {
        auto result = conn->executeWithParams(prepared.get(), makeParams(0));
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
        auto rows = TestHelper::convertResultToString(*result);
        std::sort(rows.begin(), rows.end());
        EXPECT_EQ(expected, rows) << "execution " << i << " of prepared query (issue #153)";
    }
}

// Regression test for https://github.com/LadybugDB/extensions/issues/163: a re-executed export
// wrote the rows of the earlier executions as well.
TEST_F(JsonScanPrepareTest, JsonExportRepeatedPreparedExecution163) {
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/json/build/libjson.lbug_extension")))
                    ->isSuccess());
#endif
    const auto jsonPath = TestHelper::getTempDir("jsonexport163") + "/export.json";
    auto prepared = conn->prepare(std::format(
        "COPY (UNWIND [1, 2, 3] AS id WITH id WHERE id >= $x RETURN id) TO '{}'", jsonPath));
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto exportFrom = [&](int64_t x) {
        auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), x));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        std::ifstream in(jsonPath);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    const std::string allRows = "[\n{\"id\":1},\n{\"id\":2},\n{\"id\":3}\n]\n";
    EXPECT_EQ(allRows, exportFrom(1));
    EXPECT_EQ(allRows, exportFrom(1));
    EXPECT_EQ("[\n{\"id\":3}\n]\n", exportFrom(3));
}

} // namespace testing
} // namespace lbug
