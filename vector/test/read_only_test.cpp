#include "api_test/api_test.h"
#include <format>

using namespace lbug::common;

namespace lbug {
namespace testing {

TEST_F(ApiTest, ReadOnlyDBTest) {
    if (inMemMode) {
        GTEST_SKIP();
    }
    createDBAndConn();
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/vector/build/libvector.lbug_extension")))
                    ->isSuccess());
#endif
    ASSERT_TRUE(conn->query("CREATE NODE TABLE doc (id INT64, vec FLOAT[2], PRIMARY KEY(id))")
                    ->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (d:doc {id: 1, vec: [0.1, 0.2]})")->isSuccess());
    ASSERT_TRUE(conn->query("CREATE (d:doc {id: 2, vec: [0.3, 0.1]})")->isSuccess());
    ASSERT_TRUE(conn->query("CALL CREATE_VECTOR_INDEX('doc', 'docIdx', 'vec')")->isSuccess());
    systemConfig->readOnly = true;
    createDBAndConn();
#ifndef __STATIC_LINK_EXTENSION_TEST__
    ASSERT_TRUE(conn->query(std::format("LOAD EXTENSION '{}'",
                                TestHelper::appendLbugRootPath(
                                    "extension/vector/build/libvector.lbug_extension")))
                    ->isSuccess());
#endif
    ASSERT_STREQ("Connection exception: Cannot execute write operations in a read-only database!",
        conn->query("CALL CREATE_VECTOR_INDEX('doc', 'docIdx1', 'vec')")->toString().c_str());
    ASSERT_STREQ("No active transaction for COMMIT.", conn->query("COMMIT")->toString().c_str());
    ASSERT_STREQ("Connection exception: Cannot execute write operations in a read-only database!",
        conn->query("CALL DROP_VECTOR_INDEX('doc', 'docIdx')")->toString().c_str());
    ASSERT_STREQ("No active transaction for COMMIT.", conn->query("COMMIT")->toString().c_str());
    ASSERT_TRUE(
        conn->query("CALL QUERY_VECTOR_INDEX('doc', 'docIdx', [0.1, 0.2], 1) RETURN node.id")
            ->isSuccess());
}

} // namespace testing
} // namespace lbug
