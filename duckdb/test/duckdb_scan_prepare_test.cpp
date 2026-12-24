#include <string>
#include <vector>

#include "api_test/api_test.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// Regression test for https://github.com/LadybugDB/extensions/issues/164: a cached plan kept the
// exhausted result of its first execution, so a re-executed scan returned no rows.
TEST_F(ApiTest, DuckDBScanRepeatedPreparedExecution164) {
    auto runQuery = [&](const std::string& query) {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    };
#ifndef __STATIC_LINK_EXTENSION_TEST__
    runQuery(std::format("LOAD EXTENSION '{}'",
        TestHelper::appendLbugRootPath("extension/duckdb/build/libduckdb.lbug_extension")));
#endif
    runQuery(std::format("ATTACH '{}' AS g (dbtype duckdb)",
        TestHelper::appendLbugRootPath("extension/duckdb/test/test_files/pushdown_graph.db")));
    for (const auto* query : {"LOAD FROM g.node_person WHERE age > $x RETURN name",
             "MATCH (p:g.node_person) WHERE p.age > $x RETURN p.name"}) {
        SCOPED_TRACE(query);
        auto prepared = conn->prepare(query);
        ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
        auto namesOlderThan = [&](int64_t age) {
            auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), age));
            EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
            return TestHelper::convertResultToString(*result);
        };
        EXPECT_EQ((std::vector<std::string>{"Alice", "Carol"}), namesOlderThan(30));
        EXPECT_EQ((std::vector<std::string>{"Alice", "Carol"}), namesOlderThan(30));
        EXPECT_EQ((std::vector<std::string>{"Carol"}), namesOlderThan(40));
    }
}

} // namespace testing
} // namespace lbug
