#include <memory>
#include <string>
#include <vector>

#include "api_test/api_test.h"
#include "sqlite3.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

// Regression tests for https://github.com/LadybugDB/extensions/issues/164: a cached plan kept the
// exhausted result of its first execution, so a re-executed scan returned no rows.
class SqliteScanPrepareTest : public ApiTest {
public:
    void SetUp() override {
        ApiTest::SetUp();
        sqlitePath = TestHelper::getTempDir("sqlite_scan_prepare") + "/source.db";
        runSqlite("CREATE TABLE account(id INTEGER PRIMARY KEY, name TEXT);"
                  "INSERT INTO account VALUES (1, 'Alice'), (2, 'Bob'), (3, 'Carol');");
#ifndef __STATIC_LINK_EXTENSION_TEST__
        runQuery(std::format("LOAD EXTENSION '{}'",
            TestHelper::appendLbugRootPath("extension/sqlite/build/libsqlite.lbug_extension")));
#endif
        runQuery(std::format("ATTACH '{}' AS s (dbtype sqlite)", sqlitePath));
    }

    void runSqlite(const std::string& sql) const {
        sqlite3* db = nullptr;
        ASSERT_EQ(SQLITE_OK, sqlite3_open(sqlitePath.c_str(), &db));
        EXPECT_EQ(SQLITE_OK, sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr))
            << sqlite3_errmsg(db);
        sqlite3_close(db);
    }

    void runQuery(const std::string& query) const {
        auto result = conn->query(query);
        ASSERT_TRUE(result->isSuccess()) << result->getErrorMessage();
    }

    std::vector<std::string> idsFrom(main::PreparedStatement* prepared, int64_t minID) const {
        auto result = conn->execute(prepared, std::make_pair(std::string("x"), minID));
        EXPECT_TRUE(result->isSuccess()) << result->getErrorMessage();
        return TestHelper::convertResultToString(*result);
    }

    std::string sqlitePath;
};

TEST_F(SqliteScanPrepareTest, RepeatedPreparedScan) {
    for (const auto* query : {"LOAD FROM s.account WHERE id >= $x RETURN id",
             "MATCH (a:s.account) WHERE a.id >= $x RETURN a.id"}) {
        SCOPED_TRACE(query);
        auto prepared = conn->prepare(query);
        ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
        EXPECT_EQ((std::vector<std::string>{"1", "2", "3"}), idsFrom(prepared.get(), 1));
        EXPECT_EQ((std::vector<std::string>{"1", "2", "3"}), idsFrom(prepared.get(), 1));
        EXPECT_EQ((std::vector<std::string>{"3"}), idsFrom(prepared.get(), 3));
        runSqlite("INSERT INTO account VALUES (4, 'Dan')");
        EXPECT_EQ((std::vector<std::string>{"3", "4"}), idsFrom(prepared.get(), 3));
        runSqlite("DELETE FROM account WHERE id = 4");
    }
}

TEST_F(SqliteScanPrepareTest, RepeatedPreparedScanAfterFailure) {
    auto prepared = conn->prepare("LOAD FROM s.account WHERE id >= $x RETURN id");
    ASSERT_TRUE(prepared->isSuccess()) << prepared->getErrorMessage();
    EXPECT_EQ((std::vector<std::string>{"3"}), idsFrom(prepared.get(), 3));
    runSqlite("ALTER TABLE account RENAME TO moved");
    auto result = conn->execute(prepared.get(), std::make_pair(std::string("x"), int64_t{3}));
    ASSERT_FALSE(result->isSuccess());
    EXPECT_NE(std::string::npos, result->getErrorMessage().find("no such table"))
        << result->getErrorMessage();
    runSqlite("ALTER TABLE moved RENAME TO account");
    EXPECT_EQ((std::vector<std::string>{"3"}), idsFrom(prepared.get(), 3));
}

} // namespace testing
} // namespace lbug
