#include <cstdlib>
#include <string>
#include <vector>

#include "api_test/api_test.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// Regression test for https://github.com/LadybugDB/extensions/issues/164: a cached plan kept the
// exhausted result of its first execution, so a re-executed scan returned no rows.
TEST_F(ApiTest, PgClientScanRepeatedPreparedExecution164) {
    const auto* connectionString = std::getenv("PG_CLIENT_CONNECTION_STRING");
    if (connectionString == nullptr) {
        GTEST_SKIP() << "PG_CLIENT_CONNECTION_STRING is not set";
    }
    auto runQuery = [&](const std::string& query) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    };
#ifndef __STATIC_LINK_EXTENSION_TEST__
    runQuery(std::format("LOAD EXTENSION '{}'",
        TestHelper::appendLbugRootPath("extension/pg_client/build/libpg_client.lbug_extension")));
#endif
    runQuery(std::format("ATTACH '{}' AS p (dbtype PG_CLIENT)", connectionString));
    auto prepared = conn->prepare("LOAD FROM p.node_person WHERE age > $x RETURN name");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    auto namesOlderThan = [&](int64_t x) {
        auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), x));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    };
    EXPECT_EQ((std::vector<std::string>{"Charlie", "Eve"}), namesOlderThan(30));
    EXPECT_EQ((std::vector<std::string>{"Charlie", "Eve"}), namesOlderThan(30));
    EXPECT_EQ((std::vector<std::string>{"Charlie"}), namesOlderThan(32));
}

} // namespace testing
} // namespace lbug
