#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "api_test/api_test.h"
#include "test_helper/test_helper.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// Regression test for https://github.com/LadybugDB/extensions/issues/153: a Lance scan in a
// reused physical plan returned every row the first time and no rows afterwards. Re-executing
// a prepared (or otherwise cached) `CALL LANCE_SCAN(...)` / `LOAD FROM ... (file_format =
// 'lance')` query reused the exhausted reader stream because LanceScanSharedState inherited
// the no-op TableFuncSharedState::resetState, which TableFunctionCall::prepareForReuse()
// calls on the cached-plan fast path.
TEST_F(ApiTest, LanceScanRepeatedPreparedExecution153) {
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/lance/build/liblance.lbug_extension")))
                    ->isSuccess());
#endif
    const auto datasetPath =
        TestHelper::appendLbugRootPath("extension/lance/test/lance_data/nodes_user.lance");
    // nodes_user.lance holds 4 rows with ids 75, 100, 250, 300.
    const std::vector<std::string> queries = {
        std::format("CALL LANCE_SCAN('{}') WHERE id >= $x RETURN id", datasetPath),
        std::format("LOAD FROM '{}' (file_format = 'lance') WHERE id >= $x RETURN id", datasetPath),
    };
    auto makeParams = [](int64_t x) {
        std::unordered_map<std::string, std::unique_ptr<Value>> params;
        params["x"] = std::make_unique<Value>(x);
        return params;
    };
    const std::vector<std::string> expected{"100", "250", "300", "75"};
    for (const auto& query : queries) {
        auto prepared = conn->prepareWithParams(query, makeParams(0));
        ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage() << " query: " << query;
        for (auto i = 0; i < 3; i++) {
            auto result = conn->executeWithParams(prepared.get(), makeParams(0));
            ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage() << " query: " << query;
            auto rows = TestHelper::convertResultToString(*result);
            std::sort(rows.begin(), rows.end());
            EXPECT_EQ(expected, rows)
                << "execution " << i << " of prepared query: " << query << " (issue #153)";
        }
    }
}

} // namespace testing
} // namespace lbug
