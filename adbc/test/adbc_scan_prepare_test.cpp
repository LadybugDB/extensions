#include <string>
#include <vector>

#include "api_test/api_test.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// Regression test for https://github.com/LadybugDB/extensions/issues/164: a cached plan kept the
// exhausted result of its first execution, so a re-executed scan returned no rows.
TEST_F(ApiTest, ADBCScanRepeatedPreparedExecution164) {
    auto runQuery = [&](const std::string& query) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    };
#ifndef __STATIC_LINK_EXTENSION_TEST__
    runQuery(std::format("LOAD EXTENSION '{}'",
        TestHelper::appendLbugRootPath("extension/adbc/build/libadbc.lbug_extension")));
#endif
    runQuery(std::format("ATTACH '{}' AS a (dbtype adbc, driver='duckdb', tables='games')",
        TestHelper::appendLbugRootPath("extension/adbc/test/adbc.duckdb")));
    auto prepared = conn->prepare("LOAD FROM a.games WHERE score >= $x RETURN title");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto titlesFrom = [&](int64_t x) {
        auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), x));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    EXPECT_EQ((std::vector<std::string>{"Celeste", "Portal"}), titlesFrom(94));
    EXPECT_EQ((std::vector<std::string>{"Celeste", "Portal"}), titlesFrom(94));
    EXPECT_EQ((std::vector<std::string>{"Portal"}), titlesFrom(95));
}

} // namespace testing
} // namespace lbug
