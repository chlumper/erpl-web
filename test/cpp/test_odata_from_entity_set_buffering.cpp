#include "catch.hpp"
#include "odata_read_functions.hpp"
#include "odata_client.hpp"
#include "odata_edm.hpp"
#include "http_client.hpp"
#include <algorithm>

using namespace erpl_web;

// Minimal OData V4 EDM for a Customers entity set with id (String) and name (String).
// Pre-populated in EdmCache so GetResultTypes() never needs a real metadata HTTP request.
static const std::string MINIMAL_EDM_XML = R"(<?xml version="1.0" encoding="utf-8"?>
<edmx:Edmx Version="4.0" xmlns:edmx="http://docs.oasis-open.org/odata/ns/edmx">
  <edmx:DataServices>
    <Schema Namespace="Test" xmlns="http://docs.oasis-open.org/odata/ns/edm">
      <EntityType Name="Customer">
        <Key><PropertyRef Name="id"/></Key>
        <Property Name="id" Type="Edm.String" Nullable="false"/>
        <Property Name="name" Type="Edm.String"/>
      </EntityType>
      <EntityContainer Name="Container">
        <EntitySet Name="Customers" EntityType="Test.Customer"/>
      </EntityContainer>
    </Schema>
  </edmx:DataServices>
</edmx:Edmx>)";

// Use loopback on a port that is almost certainly closed. Any HTTP attempt would
// get ECONNREFUSED immediately, so a test that mistakenly triggers a network
// call fails fast rather than hanging.
static const std::string TEST_URL = "http://127.0.0.1:65534/TestService/Customers";
static const std::string METADATA_URL = "http://127.0.0.1:65534/TestService/$metadata";

// Two-row OData V4 payload.
static const std::string TWO_ROW_V4_JSON =
    R"({"value":[{"id":"1","name":"Alice"},{"id":"2","name":"Bob"}]})";

// Two-row OData V2 payload (the "d.results" envelope format used by SAP systems).
static const std::string TWO_ROW_V2_JSON =
    R"({"d":{"results":[{"id":"1","name":"Alice"},{"id":"2","name":"Bob"}]}})";

// Populate the global EdmCache singleton for the test metadata URL.
static void SeedEdmCache() {
    auto edmx = Edmx::FromXml(MINIMAL_EDM_XML);
    EdmCache::GetInstance().Set(METADATA_URL, edmx);
}

static std::shared_ptr<ODataEntitySetClient> MakeClient(ODataVersion version) {
    auto http_client = std::make_shared<HttpClient>();
    HttpUrl url(TEST_URL);
    auto auth_params = std::make_shared<HttpAuthParams>();
    auto client = std::make_shared<ODataEntitySetClient>(http_client, url, auth_params);
    client->SetODataVersionDirectly(version);
    return client;
}

// ============================================================================
// Column-name extraction from initial_content
// ============================================================================

TEST_CASE("FromEntitySetClient - extracts column names from OData V4 initial_content") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V4), TWO_ROW_V4_JSON);

    auto names = bind_data->GetResultNames();
    REQUIRE_FALSE(names.empty());
    bool has_id   = std::find(names.begin(), names.end(), "id")   != names.end();
    bool has_name = std::find(names.begin(), names.end(), "name") != names.end();
    REQUIRE(has_id);
    REQUIRE(has_name);
}

TEST_CASE("FromEntitySetClient - extracts column names from OData V2 initial_content") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V2), TWO_ROW_V2_JSON);

    auto names = bind_data->GetResultNames();
    REQUIRE_FALSE(names.empty());
    bool has_id   = std::find(names.begin(), names.end(), "id")   != names.end();
    bool has_name = std::find(names.begin(), names.end(), "name") != names.end();
    REQUIRE(has_id);
    REQUIRE(has_name);
}

// ============================================================================
// Rows are pre-buffered (HasMoreResults is true immediately, no HTTP needed)
// ============================================================================

TEST_CASE("FromEntitySetClient - HasMoreResults is true after initial_content buffered") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V4), TWO_ROW_V4_JSON);
    REQUIRE(bind_data->HasMoreResults());
}

// ============================================================================
// Regression test (Issue #37): first_page_cached_ must be true so that the
// next EnsureInitialized() call skips PrefetchFirstPage() and does not issue
// a redundant GET. Against SAP ODP that GET returns the full dataset, causing
// N rows to become 2N (or more) in the query result.
//
// Observable proof: calling PrefetchFirstPage() on a bind_data whose
// first_page_cached_ is already true is a documented no-op. If first_page_cached_
// were false (the pre-fix behaviour), PrefetchFirstPage() would call
// odata_client->Get() which connects to 127.0.0.1:65534. That port is closed
// → ECONNREFUSED → std::runtime_error. REQUIRE_NOTHROW catches the regression.
// ============================================================================

TEST_CASE("FromEntitySetClient - regression: first_page_cached_ set after initial_content") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V4), TWO_ROW_V4_JSON);

    // Must not throw: first_page_cached_ is true, so PrefetchFirstPage returns immediately.
    REQUIRE_NOTHROW(bind_data->PrefetchFirstPage());

    // Result names must still be correct after the redundant call.
    auto names = bind_data->GetResultNames();
    bool has_id   = std::find(names.begin(), names.end(), "id")   != names.end();
    bool has_name = std::find(names.begin(), names.end(), "name") != names.end();
    REQUIRE(has_id);
    REQUIRE(has_name);
}

TEST_CASE("FromEntitySetClient - regression: OData V2 path also sets first_page_cached_") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V2), TWO_ROW_V2_JSON);

    REQUIRE_NOTHROW(bind_data->PrefetchFirstPage());
}

// ============================================================================
// Empty initial_content: no pre-buffering, but HasMoreResults is still true
// because first_page_cached_ is false (data will be fetched on demand).
// ============================================================================

TEST_CASE("FromEntitySetClient - empty initial_content leaves data to be fetched") {
    // No EdmCache seeding needed here: with empty initial_content the JSON
    // parsing branch is skipped entirely and HasMoreResults() returns true
    // via the !first_page_cached_ check, without any metadata fetch.
    auto bind_data = ODataReadBindData::FromEntitySetClient(MakeClient(ODataVersion::V4), "");
    REQUIRE(bind_data->HasMoreResults());
}

// ============================================================================
// Row-count assertions — the core symptom of the duplication bug is N rows
// becoming 2N. None of the tests above count rows, so a future double-buffer
// regression would pass undetected without these.
// ============================================================================

TEST_CASE("FromEntitySetClient - exactly 2 rows buffered from V4 initial_content, not 4") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(
        MakeClient(ODataVersion::V4), TWO_ROW_V4_JSON);

    duckdb::DataChunk chunk;
    chunk.Initialize(duckdb::Allocator::DefaultAllocator(), bind_data->GetResultTypes());
    bind_data->FetchNextResult(chunk);
    REQUIRE(chunk.size() == 2);
}

TEST_CASE("FromEntitySetClient - exactly 2 rows buffered from V2 initial_content, not 4") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(
        MakeClient(ODataVersion::V2), TWO_ROW_V2_JSON);

    duckdb::DataChunk chunk;
    chunk.Initialize(duckdb::Allocator::DefaultAllocator(), bind_data->GetResultTypes());
    bind_data->FetchNextResult(chunk);
    REQUIRE(chunk.size() == 2);
}

// ============================================================================
// Multi-page scenario: ODP orchestrator creates a fresh FromEntitySetClient
// bind_data per ODQ page. Each bind_data must buffer only its own rows.
// ============================================================================

TEST_CASE("FromEntitySetClient - second page bind_data buffers only its own rows") {
    SeedEdmCache();
    auto client = MakeClient(ODataVersion::V2);

    // Page 1
    auto bind1 = ODataReadBindData::FromEntitySetClient(client, TWO_ROW_V2_JSON);
    duckdb::DataChunk chunk1;
    chunk1.Initialize(duckdb::Allocator::DefaultAllocator(), bind1->GetResultTypes());
    bind1->FetchNextResult(chunk1);
    REQUIRE(chunk1.size() == 2);

    // Page 2 — fresh bind_data, same client
    auto bind2 = ODataReadBindData::FromEntitySetClient(client, TWO_ROW_V2_JSON);
    duckdb::DataChunk chunk2;
    chunk2.Initialize(duckdb::Allocator::DefaultAllocator(), bind2->GetResultTypes());
    bind2->FetchNextResult(chunk2);
    REQUIRE(chunk2.size() == 2);  // not 4 — no carry-over from page 1
}

// ============================================================================
// Delta link on last page: the final ODQ page carries __delta instead of
// __next. The bind_data must signal end-of-data after consuming it.
// ============================================================================

// SAP ODP V2 final page: has __delta (delta token), no __next.
static const std::string LAST_PAGE_V2_JSON = R"({
  "d": {
    "results": [
      {"id": "3", "name": "Carol"}
    ],
    "__delta": "https://sap.example.invalid/odata/...?!deltatoken='D20260505131906_000023'"
  }
})";

TEST_CASE("FromEntitySetClient - delta link on last page: HasMoreResults is false after consume") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(
        MakeClient(ODataVersion::V2), LAST_PAGE_V2_JSON);

    duckdb::DataChunk chunk;
    chunk.Initialize(duckdb::Allocator::DefaultAllocator(), bind_data->GetResultTypes());
    bind_data->FetchNextResult(chunk);
    REQUIRE(chunk.size() == 1);
    REQUIRE_FALSE(bind_data->HasMoreResults());
}

// ============================================================================
// __next inside initial_content: the ODP orchestrator owns cross-page
// navigation via pending_next_url_. The inner bind_data must NOT fire a live
// odata_client->Get() for pages with fewer than STANDARD_VECTOR_SIZE rows.
//
// If FetchAdditionalPagesIfNeeded sees HasNextPage=true and row_buffer < 2048,
// it calls odata_client->Get(true). Before this fix, Get(true) with
// current_response==nullptr fell through to DoHttpGet(base_url), issuing a
// bare GET that bypasses the ODQ subscription and maxpagesize constraint.
// That bare GET returns the full dataset, causing Nx duplication.
//
// Observable proof: 1 row < 2048 forces FetchAdditionalPagesIfNeeded to run.
// If it issues a real request it hits 127.0.0.1:65534 → ECONNREFUSED → throws.
// ============================================================================

static const std::string SINGLE_ROW_WITH_NEXT_V2_JSON = R"({
  "d": {
    "results": [
      {"id": "1", "name": "Alice"}
    ],
    "__next": "http://127.0.0.1:65534/TestService/Customers?$skiptoken=1"
  }
})";

TEST_CASE("FromEntitySetClient - __next in initial_content: inner bind_data must not issue live GET") {
    SeedEdmCache();
    auto bind_data = ODataReadBindData::FromEntitySetClient(
        MakeClient(ODataVersion::V2), SINGLE_ROW_WITH_NEXT_V2_JSON);

    duckdb::DataChunk chunk;
    chunk.Initialize(duckdb::Allocator::DefaultAllocator(), bind_data->GetResultTypes());

    // 1 row < STANDARD_VECTOR_SIZE: FetchAdditionalPagesIfNeeded fires if
    // HasNextPage=true. A live request would hit the closed port and throw.
    REQUIRE_NOTHROW(bind_data->FetchNextResult(chunk));
    REQUIRE(chunk.size() == 1);
}
