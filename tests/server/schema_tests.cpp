#include "server/schema.h"

#include <gtest/gtest.h>

namespace {

constexpr auto kFields = R"([{"name":"title","type":"text","required":true},{"name":"count","type":"integer","required":false},{"name":"visible","type":"boolean","required":false},{"name":"meta","type":"json","required":false}])";

TEST(SchemaTests, AcceptsTypedFieldsAndOptionalNull) {
    EXPECT_FALSE(dockbase::server::validate_field_definitions(kFields));
    EXPECT_FALSE(dockbase::server::validate_record_fields(kFields,
        R"({"title":"hello","count":3,"visible":false,"meta":{"tag":"x"}})"));
    EXPECT_FALSE(dockbase::server::validate_record_fields(kFields,
        R"({"title":"hello","count":null})"));
}

TEST(SchemaTests, RejectsInvalidDefinitionsAndRecords) {
    EXPECT_TRUE(dockbase::server::validate_field_definitions(
        R"([{"name":"title","type":"text","required":true},{"name":"title","type":"text","required":false}])"));
    EXPECT_TRUE(dockbase::server::validate_field_definitions(
        R"([{"name":"owner_id","type":"text","required":true}])"));
    EXPECT_TRUE(dockbase::server::validate_field_definitions(
        R"([{"name":"x","type":"sql","required":true}])"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields, R"({"count":1})"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields, R"({"title":null})"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields, R"({"title":7})"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields,
        R"({"title":"x","count":3.5})"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields,
        R"({"title":"x","extra":1})"));
    EXPECT_TRUE(dockbase::server::validate_record_fields(kFields,
        R"({"title":"x","title":"y"})"));
}

TEST(SchemaTests, AllowsOnlyDeclaredScalarEqualityFilters) {
    EXPECT_FALSE(dockbase::server::validate_record_filter(kFields, "title", R"("hello")"));
    EXPECT_FALSE(dockbase::server::validate_record_filter(kFields, "count", "3"));
    EXPECT_TRUE(dockbase::server::validate_record_filter(kFields, "count", R"("3")"));
    EXPECT_TRUE(dockbase::server::validate_record_filter(kFields, "unknown", "3"));
    EXPECT_TRUE(dockbase::server::validate_record_filter(kFields, "meta", R"({"x":1})"));
    EXPECT_TRUE(dockbase::server::validate_record_filter(kFields, "title') OR 1=1 --",
                                                         R"("hello")"));
}

} // namespace
