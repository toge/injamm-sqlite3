#include <catch2/catch_test_macros.hpp>
#include <injamm/engine.hpp>
#include <injamm/sqlite3/adapter.hpp>
#include <injamm/sqlite3/engine.hpp>
#include <sqlite3.h>
#include <atomic>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <new>
#include <ranges>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(__SANITIZE_ADDRESS__)
#define INJAMM_TEST_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define INJAMM_TEST_ASAN 1
#endif
#endif

namespace {
std::atomic<bool> fail_next_allocation{false};
std::atomic<bool> allocation_failure_triggered{false};
}

#if !defined(INJAMM_TEST_ASAN)
// bad_alloc 注入用にグローバル new を差し替える（armed 時のみ次の確保を失敗させる）
void* operator new(std::size_t size) {
  if (fail_next_allocation.exchange(false, std::memory_order_relaxed)) {
    allocation_failure_triggered.store(true, std::memory_order_relaxed);
    throw std::bad_alloc();
  }
  if (void* p = std::malloc(size == 0 ? 1 : size)) {
    return p;
  }
  throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, std::nothrow_t const&) noexcept {
  if (fail_next_allocation.exchange(false, std::memory_order_relaxed)) {
    allocation_failure_triggered.store(true, std::memory_order_relaxed);
    return nullptr;
  }
  return std::malloc(size == 0 ? 1 : size);
}
void* operator new[](std::size_t size, std::nothrow_t const& tag) noexcept { return ::operator new(size, tag); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::nothrow_t const&) noexcept { std::free(p); }
void operator delete[](void* p, std::nothrow_t const&) noexcept { std::free(p); }
#endif

struct test_db {
  sqlite3* db = nullptr;
  test_db() {
    sqlite3_open(":memory:", &db);
    sqlite3_exec(db, "CREATE TABLE users (id INTEGER, name TEXT, email TEXT)", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "INSERT INTO users VALUES (1, 'Alice', 'alice@example.com')", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "INSERT INTO users VALUES (2, 'Bob', 'bob@example.com')", nullptr, nullptr, nullptr);
  }
  ~test_db() { sqlite3_close(db); }
};

sqlite3_stmt* prepare(const test_db& db, const char* sql) {
  sqlite3_stmt* stmt;
  sqlite3_prepare_v2(db.db, sql, -1, &stmt, nullptr);
  return stmt;
}

static_assert(std::input_iterator<injamm::sqlite3::sqlite3_result::iterator>);
static_assert(std::ranges::input_range<injamm::sqlite3::sqlite3_result>);
static_assert(!std::is_copy_constructible_v<injamm::sqlite3::sqlite3_result>);
static_assert(!std::is_copy_assignable_v<injamm::sqlite3::sqlite3_result>);
static_assert(std::is_move_constructible_v<injamm::sqlite3::sqlite3_result>);
static_assert(std::is_move_assignable_v<injamm::sqlite3::sqlite3_result>);

TEST_CASE("sqlite3_result null and step errors", "[sqlite3]") {
  SECTION("null stmt is empty result") {
    auto rs = injamm::sqlite3::sqlite3_result{nullptr};
    CHECK_FALSE(rs.has_error());
    auto it = rs.begin();
    auto end = rs.end();
    CHECK(it == end);
    CHECK_FALSE(it != end);
    CHECK(rs.last_rc() == SQLITE_DONE);
    CHECK_FALSE(rs.has_error());
  }

  SECTION("sqlite3_step error is reported") {
    test_db db;
    sqlite3_stmt* stmt = prepare(db, "SELECT abs(-9223372036854775808) AS v");
    REQUIRE(stmt != nullptr);
    auto rs = injamm::sqlite3::sqlite3_result{stmt};
    CHECK_FALSE(rs.has_error());

    int rows = 0;
    for (auto const& row : rs) {
      (void)row;
      ++rows;
    }
    CHECK(rows == 0);
    CHECK(rs.last_rc() == SQLITE_ERROR);
    CHECK(rs.has_error());
    sqlite3_finalize(stmt);
  }

  SECTION("operator++ step error is reported") {
    test_db db;
    sqlite3_stmt* stmt = prepare(
        db, "SELECT abs(v) AS v FROM (SELECT 1 AS v UNION ALL SELECT -9223372036854775808 AS v)");
    REQUIRE(stmt != nullptr);
    auto rs = injamm::sqlite3::sqlite3_result{stmt};

    int rows = 0;
    for (auto const& row : rs) {
      CHECK(row.find("v") == "1");
      ++rows;
    }
    CHECK(rows == 1);
    CHECK(rs.last_rc() == SQLITE_ERROR);
    CHECK(rs.has_error());
    sqlite3_finalize(stmt);
  }

  SECTION("advancing past done preserves last_rc") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    REQUIRE(stmt != nullptr);
    auto rs = injamm::sqlite3::sqlite3_result{stmt};
    auto it = rs.begin();
    REQUIRE(it != rs.end());
    ++it;
    REQUIRE(it != rs.end());
    ++it;
    REQUIRE(it == rs.end());
    REQUIRE(rs.last_rc() == SQLITE_DONE);

    ++it;
    CHECK(it == rs.end());
    CHECK(rs.last_rc() == SQLITE_DONE);
    CHECK_FALSE(rs.has_error());
    sqlite3_finalize(stmt);
  }

  SECTION("advancing past error preserves last_rc") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT abs(-9223372036854775808) AS v");
    REQUIRE(stmt != nullptr);
    auto rs = injamm::sqlite3::sqlite3_result{stmt};
    auto it = rs.begin();
    REQUIRE(it == rs.end());
    REQUIRE(rs.last_rc() == SQLITE_ERROR);

    ++it;
    CHECK(it == rs.end());
    CHECK(rs.last_rc() == SQLITE_ERROR);
    CHECK(rs.has_error());
    sqlite3_finalize(stmt);
  }

  SECTION("move resets source state") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    REQUIRE(stmt != nullptr);
    auto rs    = injamm::sqlite3::sqlite3_result{stmt};
    auto moved = std::move(rs);
    CHECK(rs.stmt_ == nullptr);
    CHECK_FALSE(rs.started_);
    CHECK(rs.last_rc() == SQLITE_OK);
    CHECK_FALSE(rs.col_names_cached_);

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{name}}{{/.}}");
    auto result = eng.render(moved);
    REQUIRE(result.has_value());
    CHECK(*result == "AliceBob");
    sqlite3_finalize(stmt);
  }

  SECTION("runtime_engine render leaves step error inspectable") {
    test_db db;
    sqlite3_stmt* stmt = prepare(db, "SELECT abs(-9223372036854775808) AS v");
    REQUIRE(stmt != nullptr);
    auto rs = injamm::sqlite3::sqlite3_result{stmt};
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("start{{#.}}{{v}}{{/.}}");
    auto result = eng.render(rs);
    REQUIRE(result.has_value());
    CHECK(*result == "start");
    CHECK(rs.last_rc() == SQLITE_ERROR);
    CHECK(rs.has_error());
    sqlite3_finalize(stmt);
  }
}

// コンパイルエラーのあるテンプレートは render 前にエラーを返し out を変更しない
TEST_CASE("runtime_engine compile error", "[sqlite3]") {
  test_db db;
  sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
  REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
  auto row = injamm::sqlite3::sqlite3_row_view{stmt};
  auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if x}}");

  std::string out = "keep";
  auto r_out = eng.render(row, out);
  REQUIRE_FALSE(r_out.has_value());
  CHECK(r_out.error().ec == injamm::error_code::unexpected_end);
  CHECK(out == "keep");

  auto r_str = eng.render(row);
  REQUIRE_FALSE(r_str.has_value());
  CHECK(r_str.error().ec == r_out.error().ec);
  CHECK(r_str.error().position == r_out.error().position);

  // sqlite3_result でもコンパイルエラー時はカーソルを消費せず out も変更しない
  sqlite3_stmt* rs_stmt = prepare(db, "SELECT name FROM users ORDER BY id");
  auto rs = injamm::sqlite3::sqlite3_result{rs_stmt};
  auto rs_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#if x}}");
  std::string rs_out = "keep";
  auto r_rs_out = rs_eng.render(rs, rs_out);
  REQUIRE_FALSE(r_rs_out.has_value());
  CHECK(r_rs_out.error().ec == injamm::error_code::unexpected_end);
  CHECK(rs_out == "keep");
  CHECK_FALSE(rs.started_);

  auto r_rs_str = rs_eng.render(rs);
  REQUIRE_FALSE(r_rs_str.has_value());
  CHECK(r_rs_str.error().ec == r_rs_out.error().ec);
  CHECK_FALSE(rs.started_);
  sqlite3_finalize(rs_stmt);

  // コンパイルエラー時は sink / partial 版もエラーを返し出力しない
  int chunks = 0;
  injamm::callback_sink err_sink([&](std::string_view) { ++chunks; });
  auto r_sink = eng.render(row, err_sink);
  REQUIRE_FALSE(r_sink.has_value());
  CHECK(r_sink.error().ec == injamm::error_code::unexpected_end);
  err_sink.flush();
  CHECK(chunks == 0);
  auto r_named = eng.render(row, "greet");
  REQUIRE_FALSE(r_named.has_value());
  CHECK(r_named.error().ec == injamm::error_code::unexpected_end);
  auto r_named_sink = eng.render(row, "greet", err_sink);
  REQUIRE_FALSE(r_named_sink.has_value());
  CHECK(r_named_sink.error().ec == injamm::error_code::unexpected_end);
  err_sink.flush();
  CHECK(chunks == 0);

  // 既存エラー付きのプリコンパイル済みバイトコードはエラーと未正規化 partial を変更せず維持する
  using row_t = injamm::sqlite3::sqlite3_row_view;
  auto err_bc = injamm::detail::bc_compile<row_t>("{{name}}");
  auto unnorm_partial = std::make_shared<injamm::detail::bytecode>(
      injamm::detail::bc_compile<row_t>("{{name}}"));
  REQUIRE(unnorm_partial->needs_partial_scope_update(&injamm::detail::root_may_have_key<row_t>));
  err_bc.partial_entries.push_back(
      injamm::detail::partial_entry{.name = "p", .bc = unnorm_partial, .local = false});
  err_bc.error = injamm::error_ctx{.position = 7, .ec = injamm::error_code::syntax_error, .custom_error_message = "preset"};
  auto const* orig_partial_bc = err_bc.partial_entries.back().bc.get();
  injamm::sqlite3::runtime_engine<row_t> err_bc_eng(std::move(err_bc));
  CHECK(err_bc_eng.get_bytecode().error.ec == injamm::error_code::syntax_error);
  CHECK(err_bc_eng.get_bytecode().error.position == 7);
  CHECK(err_bc_eng.get_bytecode().error.custom_error_message == "preset");
  REQUIRE_FALSE(err_bc_eng.get_bytecode().partial_entries.empty());
  CHECK(err_bc_eng.get_bytecode().partial_entries.back().bc.get() == orig_partial_bc);
  CHECK(err_bc_eng.get_bytecode().partial_entries.back().bc->needs_partial_scope_update(
      &injamm::detail::root_may_have_key<row_t>));

  // コンパイルエラーを含む partial は名前指定・sink 版ともに出力せずエラーを返す
  auto bad = injamm::make_partial<injamm::sqlite3::sqlite3_row_view>("bad", "Hello {{#if name}}");
  auto bad_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
      "prefix {{> bad}}", std::vector<injamm::detail::partial_entry>{std::move(bad)});
  int bad_chunks = 0;
  injamm::callback_sink bad_sink([&](std::string_view) { ++bad_chunks; });
  auto r_bad = bad_eng.render(row, "bad", bad_sink);
  REQUIRE_FALSE(r_bad.has_value());
  CHECK(r_bad.error().ec == injamm::error_code::unexpected_end);
  bad_sink.flush();
  CHECK(bad_chunks == 0);
  auto r_bad_str = bad_eng.render(row, "bad");
  REQUIRE_FALSE(r_bad_str.has_value());
  CHECK(r_bad_str.error().ec == injamm::error_code::unexpected_end);
  // 通常描画 ({{> bad}}) でも partial のコンパイルエラーが返る
  auto r_bad_normal = bad_eng.render(row);
  REQUIRE_FALSE(r_bad_normal.has_value());
  CHECK(r_bad_normal.error().ec == injamm::error_code::unexpected_end);
  // リテラル先行時も partial 到達前の部分出力をせず、out を変更しない
  auto r_bad_normal_sink = bad_eng.render(row, bad_sink);
  REQUIRE_FALSE(r_bad_normal_sink.has_value());
  CHECK(r_bad_normal_sink.error().ec == injamm::error_code::unexpected_end);
  bad_sink.flush();
  CHECK(bad_chunks == 0);
  std::string bad_out = "keep";
  auto r_bad_out = bad_eng.render(row, bad_out);
  REQUIRE_FALSE(r_bad_out.has_value());
  CHECK(r_bad_out.error().ec == injamm::error_code::unexpected_end);
  CHECK(bad_out == "keep");

  // 未使用のコンパイルエラー partial は通常描画を壊さず、名前指定時のみエラーになる
  auto good_partial = injamm::make_partial<injamm::sqlite3::sqlite3_row_view>("good", "ok");
  auto unused_bad = injamm::make_partial<injamm::sqlite3::sqlite3_row_view>("unused_bad", "{{#if name}}");
  auto mixed_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
      "{{> good}}", std::vector<injamm::detail::partial_entry>{std::move(good_partial), std::move(unused_bad)});
  auto mixed_ok = mixed_eng.render(row);
  REQUIRE(mixed_ok.has_value());
  CHECK(*mixed_ok == "ok");
  auto mixed_bad = mixed_eng.render(row, "unused_bad");
  REQUIRE_FALSE(mixed_bad.has_value());
  CHECK(mixed_bad.error().ec == injamm::error_code::unexpected_end);

  sqlite3_stmt* bad_rs_stmt = prepare(db, "SELECT name FROM users ORDER BY id");
  auto bad_rs = injamm::sqlite3::sqlite3_result{bad_rs_stmt};
  auto bad_rs_partial = injamm::make_partial<injamm::sqlite3::sqlite3_result>("bad_rs", "{{#.}}{{name}}{{/.}}{{#if x}}");
  auto bad_rs_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>(
      "prefix {{> bad_rs}}", std::vector<injamm::detail::partial_entry>{std::move(bad_rs_partial)});
  int bad_rs_chunks = 0;
  injamm::callback_sink bad_rs_sink([&](std::string_view) { ++bad_rs_chunks; });
  auto r_bad_rs = bad_rs_eng.render(bad_rs, "bad_rs", bad_rs_sink);
  REQUIRE_FALSE(r_bad_rs.has_value());
  CHECK(r_bad_rs.error().ec == injamm::error_code::unexpected_end);
  bad_rs_sink.flush();
  CHECK(bad_rs_chunks == 0);
  CHECK_FALSE(bad_rs.started_);

  // 通常描画・通常 sink 描画でも partial のコンパイルエラーを返しカーソルを消費しない
  auto r_bad_rs_normal = bad_rs_eng.render(bad_rs);
  REQUIRE_FALSE(r_bad_rs_normal.has_value());
  CHECK(r_bad_rs_normal.error().ec == injamm::error_code::unexpected_end);
  CHECK_FALSE(bad_rs.started_);
  int bad_rs_normal_chunks = 0;
  injamm::callback_sink bad_rs_normal_sink([&](std::string_view) { ++bad_rs_normal_chunks; });
  auto r_bad_rs_normal_sink = bad_rs_eng.render(bad_rs, bad_rs_normal_sink);
  REQUIRE_FALSE(r_bad_rs_normal_sink.has_value());
  CHECK(r_bad_rs_normal_sink.error().ec == injamm::error_code::unexpected_end);
  bad_rs_normal_sink.flush();
  CHECK(bad_rs_normal_chunks == 0);
  CHECK_FALSE(bad_rs.started_);
  std::string bad_rs_out = "keep";
  auto r_bad_rs_out = bad_rs_eng.render(bad_rs, bad_rs_out);
  REQUIRE_FALSE(r_bad_rs_out.has_value());
  CHECK(r_bad_rs_out.error().ec == injamm::error_code::unexpected_end);
  CHECK(bad_rs_out == "keep");
  CHECK_FALSE(bad_rs.started_);
  sqlite3_finalize(bad_rs_stmt);

  sqlite3_finalize(stmt);
}

TEST_CASE("runtime_engine construction OOM is reported", "[sqlite3]") {
#if defined(INJAMM_TEST_ASAN)
  SKIP("global operator new override conflicts with AddressSanitizer");
#endif
  using row_t = injamm::sqlite3::sqlite3_row_view;
  // partial を含むバイトコードで検証キャッシュ構築の確保を発生させる
  auto bc = injamm::detail::bc_compile<row_t>("{{#partialdef p}}x{{/partialdef}}{{> p}}");
  REQUIRE(bc.error.ec == injamm::error_code::none);
  REQUIRE_FALSE(bc.partial_entries.empty());

  struct arm_guard {
    ~arm_guard() { fail_next_allocation.store(false, std::memory_order_relaxed); }
  };
  [[maybe_unused]] arm_guard guard;

  allocation_failure_triggered.store(false, std::memory_order_relaxed);
  fail_next_allocation.store(true, std::memory_order_relaxed);
  injamm::sqlite3::runtime_engine<row_t> eng(std::move(bc));
  bool const armed_left = fail_next_allocation.exchange(false, std::memory_order_relaxed);
  CHECK_FALSE(armed_left);
  CHECK(allocation_failure_triggered.exchange(false, std::memory_order_relaxed));
  CHECK(eng.get_bytecode().error.ec == injamm::error_code::out_of_memory);

  test_db       db;
  sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
  REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
  auto row    = row_t{stmt};
  auto result = eng.render(row);
  REQUIRE_FALSE(result.has_value());
  CHECK(result.error().ec == injamm::error_code::out_of_memory);
  sqlite3_finalize(stmt);
}

TEST_CASE("sqlite3_row_view find recovers from bad_alloc during local cache build", "[sqlite3]") {
#if defined(INJAMM_TEST_ASAN)
  SKIP("global operator new override conflicts with AddressSanitizer");
#endif
  test_db       db;
  sqlite3_stmt* stmt = prepare(db, "SELECT id, name FROM users WHERE id = 1");
  REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
  auto row = injamm::sqlite3::sqlite3_row_view{stmt};

  struct arm_guard {
    ~arm_guard() { fail_next_allocation.store(false, std::memory_order_relaxed); }
  };
  [[maybe_unused]] arm_guard guard;

  fail_next_allocation.store(true, std::memory_order_relaxed);
  bool threw = false;
  try {
    (void)row.find("name");
  } catch (std::bad_alloc const&) {
    threw = true;
  }
  CHECK(threw);

  // 再試行時に列名キャッシュが重複・欠落せず構築し直される
  CHECK(row.find("name") == "Alice");
  CHECK(row.find("id") == "1");
  CHECK(row.local_ncols_ == 2);
  CHECK(row.local_names_.size() == 2);
  sqlite3_finalize(stmt);
}

TEST_CASE("sqlite3_result col_names cache rebuild clears partial entries", "[sqlite3]") {
  test_db       db;
  sqlite3_stmt* stmt = prepare(db, "SELECT id, name FROM users WHERE id = 1");
  REQUIRE(stmt != nullptr);
  auto rs = injamm::sqlite3::sqlite3_result{stmt};

  // OOM 失敗後に途中要素が残っていた状態を模擬する
  rs.col_names_.emplace_back("stale");
  REQUIRE_FALSE(rs.col_names_cached_);
  auto const* names = rs.col_names_ptr();
  REQUIRE(names != nullptr);
  CHECK(rs.col_names_cached_);
  CHECK(names->size() == 2);
  CHECK((*names)[0] == "id");
  CHECK((*names)[1] == "name");
  sqlite3_finalize(stmt);
}

TEST_CASE("sqlite3 adapter", "[sqlite3]") {
  // 単一行: 名前とメールをプレースホルダで展開
  SECTION("single row rendering") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name, email FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{name}} <{{email}}>");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "Alice <alice@example.com>");

    sqlite3_finalize(stmt);
  }

  // 複数行: {{#.}} セクションで各行を展開
  SECTION("multiple rows with {{#.}}") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT name FROM users ORDER BY id");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{name}} {{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "Alice Bob ");

    sqlite3_finalize(stmt);
  }

  // 整数列: 数値としてそのまま出力される
  SECTION("integer column") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT id, name FROM users WHERE id = 2");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{id}}:{{name}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "2:Bob");

    sqlite3_finalize(stmt);
  }

  // NULL 列: 空文字として出力される
  SECTION("NULL column renders empty") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT NULL AS val");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("[{{val}}]");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "[]");
    sqlite3_finalize(stmt);
  }

  // 同一行の数値列 2 つを同時参照してもリングバッファで上書きされない
  SECTION("numeric columns comparison does not alias buffers") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT 1 AS a, 2 AS b");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row = injamm::sqlite3::sqlite3_row_view{stmt};
    auto a   = row.find("a");
    auto b   = row.find("b");
    CHECK(a == "1");
    CHECK(b == "2");

    auto eng_eq = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
        "{{#if a == b}}same{{else}}diff{{/if}}");
    auto r_eq = eng_eq.render(row);
    REQUIRE(r_eq.has_value());
    CHECK(*r_eq == "diff");

    auto eng_lt = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
        "{{#if a < b}}lt{{else}}ge{{/if}}");
    auto r_lt = eng_lt.render(row);
    REQUIRE(r_lt.has_value());
    CHECK(*r_lt == "lt");
    sqlite3_finalize(stmt);

    sqlite3_stmt* fstmt = prepare(db, "SELECT CAST(1.5 AS REAL) AS x, CAST(2.5 AS REAL) AS y");
    REQUIRE(sqlite3_step(fstmt) == SQLITE_ROW);
    auto frow = injamm::sqlite3::sqlite3_row_view{fstmt};
    auto x    = frow.find("x");
    auto y    = frow.find("y");
    CHECK(x == "1.5");
    CHECK(y == "2.5");
    auto feng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
        "{{#if x == y}}same{{else}}diff{{/if}}");
    auto fr = feng.render(frow);
    REQUIRE(fr.has_value());
    CHECK(*fr == "diff");
    sqlite3_finalize(fstmt);
  }

  // BLOB 列は未対応として空ビューになる
  SECTION("BLOB column renders empty") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT x'4142' AS blob_val");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row = injamm::sqlite3::sqlite3_row_view{stmt};
    CHECK(row.find("blob_val").empty());
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("[{{blob_val}}]");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "[]");
    sqlite3_finalize(stmt);
  }

  // 非空テキスト列は if セクションで真と判定される
  SECTION("text column truthiness works in if") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT 'Pending' AS status");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if status}}YES{{else}}NO{{/if}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "YES");

    sqlite3_finalize(stmt);
  }

  // テキスト列の等値比較: {{#if status == "Pending"}} が評価される
  SECTION("enum-like text equality works in if") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT 'Pending' AS status");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if status == \"Pending\"}}YES{{else}}NO{{/if}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "YES");

    sqlite3_finalize(stmt);
  }

  // 空の結果セット: セクション内は展開されない
  SECTION("empty result set") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT name FROM users WHERE id = 999");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("before{{#.}}{{name}}{{/.}}after");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "beforeafter");

    sqlite3_finalize(stmt);
  }

  // 空結果セットで else ブロックが描画される
  SECTION("{{#.}} with else, empty") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT name FROM users WHERE id = 999");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}body{{else}}empty{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "empty");

    sqlite3_finalize(stmt);
  }

  // 非空結果セットで本体ブロックが描画される
  SECTION("{{#.}} with else, non-empty") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT name FROM users WHERE id = 1");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{name}}{{else}}empty{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "Alice");

    sqlite3_finalize(stmt);
  }

  // 整数列の数値比較: {{#if age > 18}} が評価される
  SECTION("numeric comparison with integer column") {
    test_db db;
    sqlite3_stmt* stmt = prepare(db, "SELECT id AS age FROM users WHERE id = 2");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if age > 1}}GT{{else}}LE{{/if}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "GT");
    sqlite3_finalize(stmt);

    stmt = prepare(db, "SELECT id AS age FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row2   = injamm::sqlite3::sqlite3_row_view{stmt};
    auto result2 = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if age > 1}}GT{{else}}LE{{/if}}").render(row2);
    REQUIRE(result2.has_value());
    CHECK(*result2 == "LE");
    sqlite3_finalize(stmt);
  }

  // 整数フィルタ: 文字列値でも hex / zerofill が適用される
  SECTION("integer filters on runtime values") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT 255 AS v, 7 AS n");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{v | hex}} {{n | zerofill(4)}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "ff 0007");

    sqlite3_finalize(stmt);
  }

  // TEXT 列に保存された数値でも数値比較が行われる（本体側の数値評価対応）
  SECTION("numeric comparison with text-stored value") {
    test_db db;
    sqlite3_exec(db.db, "CREATE TABLE ages (age TEXT)", nullptr, nullptr, nullptr);
    sqlite3_exec(db.db, "INSERT INTO ages VALUES ('20'), ('17')", nullptr, nullptr, nullptr);

    sqlite3_stmt* stmt = prepare(db, "SELECT age FROM ages WHERE age = '20'");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if age > 18}}GT{{else}}LE{{/if}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "GT");
    sqlite3_finalize(stmt);

    stmt = prepare(db, "SELECT age FROM ages WHERE age = '17'");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row2    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto result2 = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{#if age > 18}}GT{{else}}LE{{/if}}").render(row2);
    REQUIRE(result2.has_value());
    CHECK(*result2 == "LE");
    sqlite3_finalize(stmt);
  }

  // FLOAT 列: to_chars による小数レンダリング
  SECTION("float column rendering") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT CAST(2.5 AS REAL) AS ratio");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("x={{ratio}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "x=2.5");

    sqlite3_finalize(stmt);
  }

  // render(value, out): out をクリアして書き込む（本体 bc_execute_into の仕様）
  SECTION("render writes into provided string") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto        row    = injamm::sqlite3::sqlite3_row_view{stmt};
    auto        eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{name}}!");
    std::string out    = "[";
    auto        result = eng.render(row, out);
    REQUIRE(result.has_value());
    CHECK(out == "Alice!");

    sqlite3_finalize(stmt);
  }

  // render(value, out) が last_size_ を更新し、次回の render(value, out) で reserve ヒントとして使う
  SECTION("render into out uses last_size hint") {
    test_db       db;
    sqlite3_stmt* big_stmt = prepare(db, "SELECT printf('%.*c', 200, 'x') AS v");
    REQUIRE(big_stmt != nullptr);
    REQUIRE(sqlite3_step(big_stmt) == SQLITE_ROW);
    sqlite3_stmt* small_stmt = prepare(db, "SELECT 'a' AS v");
    REQUIRE(small_stmt != nullptr);
    REQUIRE(sqlite3_step(small_stmt) == SQLITE_ROW);

    auto eng       = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{v}}");
    auto big_row   = injamm::sqlite3::sqlite3_row_view{big_stmt};
    auto small_row = injamm::sqlite3::sqlite3_row_view{small_stmt};

    std::string out1;
    auto first = eng.render(big_row, out1);
    REQUIRE(first.has_value());
    REQUIRE(out1.size() == 200);

    std::string out2;
    auto second = eng.render(small_row, out2);
    REQUIRE(second.has_value());
    CHECK(out2 == "a");
    CHECK(out2.capacity() >= 200);

    sqlite3_finalize(big_stmt);
    sqlite3_finalize(small_stmt);
  }

  // 32 バイト以下の出力サイズヒントでは reserve しない（本体 bc_execute と同じ SSO 維持）
  SECTION("render into out does not reserve for small hint") {
    test_db       db;
    sqlite3_stmt* hint_stmt = prepare(db, "SELECT printf('%.*c', 32, 'x') AS v");
    REQUIRE(hint_stmt != nullptr);
    REQUIRE(sqlite3_step(hint_stmt) == SQLITE_ROW);
    sqlite3_stmt* small_stmt = prepare(db, "SELECT 'a' AS v");
    REQUIRE(small_stmt != nullptr);
    REQUIRE(sqlite3_step(small_stmt) == SQLITE_ROW);

    auto eng       = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{v}}");
    auto hint_row  = injamm::sqlite3::sqlite3_row_view{hint_stmt};
    auto small_row = injamm::sqlite3::sqlite3_row_view{small_stmt};

    std::string out1;
    auto first = eng.render(hint_row, out1);
    REQUIRE(first.has_value());
    REQUIRE(out1.size() == 32);

    std::string out2;
    auto second = eng.render(small_row, out2);
    REQUIRE(second.has_value());
    CHECK(out2 == "a");
    CHECK(out2.capacity() == std::string{}.capacity());

    sqlite3_finalize(hint_stmt);
    sqlite3_finalize(small_stmt);
  }

  // 反転セクション {{^var}}: 値が空のときだけ描画される
  SECTION("inverted section") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);

    auto row = injamm::sqlite3::sqlite3_row_view{stmt};

    auto eng_empty    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{^missing}}N{{/missing}}");
    auto empty_result = eng_empty.render(row);
    REQUIRE(empty_result.has_value());
    CHECK(*empty_result == "N");

    auto eng_nonempty    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{^name}}N{{/name}}");
    auto nonempty_result = eng_nonempty.render(row);
    REQUIRE(nonempty_result.has_value());
    CHECK(*nonempty_result == "");

    sqlite3_finalize(stmt);
  }

  // loop.is_first: 先頭行でのみ真
  SECTION("loop.is_first") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT id FROM users ORDER BY id");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{#if loop.is_first}}F{{/if}}{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "F");

    sqlite3_finalize(stmt);
  }

  // trim_blocks / lstrip_blocks オプション: タグ前後の空白・改行が除去される
  SECTION("trim_blocks and lstrip_blocks options") {
    test_db       db;
    sqlite3_stmt* stmt       = prepare(db, "SELECT name FROM users ORDER BY id");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    // trim_blocks: タグ直後の改行を除去 / lstrip_blocks: ブロックタグ前の行頭空白を除去
    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("A\n  {{#.}}{{name}}{{/.}}\nB", true, true);
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "A\nAliceBobB");

    sqlite3_finalize(stmt);
  }

  // 文字列の不等値比較: status != "Pending"
  SECTION("text inequality works in if") {
    test_db db;
    sqlite3_exec(db.db, "CREATE TABLE orders (status TEXT)", nullptr, nullptr, nullptr);
    sqlite3_exec(db.db, "INSERT INTO orders VALUES ('Pending'), ('Shipped')", nullptr, nullptr, nullptr);

    sqlite3_stmt* stmt       = prepare(db, "SELECT status FROM orders");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};

    auto eng    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{#if status != \"Pending\"}}{{status}}{{/if}}{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "Shipped");

    sqlite3_finalize(stmt);
  }

  // loop.is_even / loop.is_odd: 偶奇で交互に描画 (2026-08-22 追加)
  SECTION("loop.is_even and loop.is_odd") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto          result_set = injamm::sqlite3::sqlite3_result{stmt};
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{loop.is_even}}|{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "true|false|");
    sqlite3_finalize(stmt);

    stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto rs2 = injamm::sqlite3::sqlite3_result{stmt};
    auto eng2 = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>(
        "{{#.}}{{#loop.is_even}}E{{/loop.is_even}}{{^loop.is_even}}O{{/loop.is_even}}|{{/.}}");
    auto r2 = eng2.render(rs2);
    REQUIRE(r2.has_value());
    CHECK(*r2 == "E|O|");
    sqlite3_finalize(stmt);
  }

  // urlencode フィルタ (2026-08-22 追加)
  SECTION("urlencode filter on sqlite value") {
    test_db db;
    sqlite3_exec(db.db, "CREATE TABLE q (v TEXT)", nullptr, nullptr, nullptr);
    sqlite3_exec(db.db, "INSERT INTO q VALUES ('a b+c')", nullptr, nullptr, nullptr);
    sqlite3_stmt* stmt = prepare(db, "SELECT v FROM q");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row = injamm::sqlite3::sqlite3_row_view{stmt};
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("{{v | urlencode}}");
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "a%20b%2Bc");
    sqlite3_finalize(stmt);
  }

  // ConstMap による @var 展開 (本体 engine parity) — @var はフィールド名の別名
  SECTION("ConstMap @var expansion") {
    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row = injamm::sqlite3::sqlite3_row_view{stmt};
    std::map<std::string, std::string> consts{{"field", "name"}};
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>("Hello {{@var(field)}}!", consts);
    auto result = eng.render(row);
    REQUIRE(result.has_value());
    CHECK(*result == "Hello Alice!");
    sqlite3_finalize(stmt);
  }

  // iterator と sentinel の == / != (C++20 書き換え規則: 否定・逆順を含む)
  SECTION("iterator equality with sentinel") {
    test_db db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto rs = injamm::sqlite3::sqlite3_result{stmt};
    auto it = rs.begin();
    auto end = rs.end();
    CHECK_FALSE(it == end);
    CHECK(it != end);
    CHECK_FALSE(end == it);
    CHECK(end != it);
    ++it;
    CHECK_FALSE(it == end);
    CHECK(it != end);
    ++it;
    CHECK(it == end);
    CHECK_FALSE(it != end);
    CHECK(end == it);
    CHECK_FALSE(end != it);
    sqlite3_finalize(stmt);

    // 0 行（空結果セット）: 初回から sentinel と等価
    stmt = prepare(db, "SELECT name FROM users WHERE id = 999");
    auto empty_rs = injamm::sqlite3::sqlite3_result{stmt};
    auto empty_it = empty_rs.begin();
    auto empty_end = empty_rs.end();
    CHECK(empty_it == empty_end);
    CHECK_FALSE(empty_it != empty_end);
    sqlite3_finalize(stmt);

    // デフォルト構築 iterator は終端扱い
    CHECK(injamm::sqlite3::sqlite3_result::iterator{} == injamm::sqlite3::sqlite3_result::sentinel{});
  }

  // 単一パスカーソルのセクションフィルタ: 前方フィルタは 1 回走査で動作し、逆順/末尾基準はエラー
  SECTION("single-pass section filters") {
    static_assert(injamm::detail::single_pass_range<injamm::sqlite3::sqlite3_result>);
    test_db db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto result_set = injamm::sqlite3::sqlite3_result{stmt};
    auto eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#. | take(1)}}{{name}}{{/.}}");
    auto result = eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "Alice");
    // take(1) の検証後、次行 (Bob) を先読みしていない
    CHECK(sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);

    stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto join_rs = injamm::sqlite3::sqlite3_result{stmt};
    auto join_res = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#. | join(\",\")}}{{name}}{{/.}}").render(join_rs);
    REQUIRE(join_res.has_value());
    CHECK(*join_res == "Alice,Bob");
    sqlite3_finalize(stmt);

    for (char const* tmpl : {"{{#. | reverse}}{{name}}{{/.}}", "{{#. | take_last(1)}}{{name}}{{/.}}",
                             "{{#. | skip_last(1)}}{{name}}{{/.}}", "{{#. | take(1) | reverse}}{{name}}{{/.}}"}) {
      stmt = prepare(db, "SELECT name FROM users ORDER BY id");
      auto rs = injamm::sqlite3::sqlite3_result{stmt};
      auto r = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>(tmpl).render(rs);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().ec == injamm::error_code::type_mismatch);
      CHECK_FALSE(rs.started_);
      sqlite3_finalize(stmt);
    }
  }

  // 単一パス結果セットの #if / 反転の真偽判定は begin() を呼んで先頭行を消費する（本体仕様）
  SECTION("single-pass truthiness consumes cursor") {
    for (auto const& [tmpl, expected] : {std::pair<std::string_view, std::string_view>{"{{#if .}}T{{else}}F{{/if}}", "T"},
                                          std::pair<std::string_view, std::string_view>{"{{^.}}N{{else}}E{{/.}}", "E"}}) {
      test_db       db;
      sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users ORDER BY id");
      auto          rs   = injamm::sqlite3::sqlite3_result{stmt};
      auto          r    = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>(tmpl).render(rs);
      REQUIRE(r.has_value());
      CHECK(*r == expected);
      CHECK(rs.started_);
      CHECK(rs.last_rc() == SQLITE_ROW);
      // begin() で先頭行（Alice）まで進んでいるため、次の step は次行（Bob）になる
      REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
      auto const* name = reinterpret_cast<char const*>(sqlite3_column_text(stmt, 0));
      CHECK(std::string_view{name ? name : ""} == "Bob");
      sqlite3_finalize(stmt);
    }

    test_db       db;
    sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 999");
    auto          rs   = injamm::sqlite3::sqlite3_result{stmt};
    auto r = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#if .}}T{{else}}F{{/if}}").render(rs);
    REQUIRE(r.has_value());
    CHECK(*r == "F");
    CHECK(rs.last_rc() == SQLITE_DONE);
    sqlite3_finalize(stmt);
  }

  // partials レジストリ ({{> name}}) / make_partial / 単独描画 — 本体 engine parity
  SECTION("partials") {
    test_db db;

    // sqlite3_row_view 向け partial: {{> name}} 展開と単独描画
    sqlite3_stmt* stmt = prepare(db, "SELECT name, email FROM users WHERE id = 1");
    REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
    auto row = injamm::sqlite3::sqlite3_row_view{stmt};
    auto row_partial = injamm::make_partial<injamm::sqlite3::sqlite3_row_view>("row", "{{name}} <{{email}}>");
    auto row_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_row_view>(
        "User: {{> row}}", std::vector<injamm::detail::partial_entry>{std::move(row_partial)});
    auto row_result = row_eng.render(row);
    REQUIRE(row_result.has_value());
    CHECK(*row_result == "User: Alice <alice@example.com>");
    auto row_named = row_eng.render(row, "row");
    REQUIRE(row_named.has_value());
    CHECK(*row_named == "Alice <alice@example.com>");
    sqlite3_finalize(stmt);

    // sqlite3_result 向け partial: 行ループを含む partial を {{> name}} と単独描画で検証
    auto list_partial = injamm::make_partial<injamm::sqlite3::sqlite3_result>("list", "{{#.}}[{{name}}]{{/.}}");
    auto result_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>(
        "Users: {{> list}}", std::vector<injamm::detail::partial_entry>{std::move(list_partial)});

    stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto result_set = injamm::sqlite3::sqlite3_result{stmt};
    auto result = result_eng.render(result_set);
    REQUIRE(result.has_value());
    CHECK(*result == "Users: [Alice][Bob]");
    sqlite3_finalize(stmt);

    stmt = prepare(db, "SELECT name FROM users ORDER BY id");
    auto result_set2 = injamm::sqlite3::sqlite3_result{stmt};
    auto named_result = result_eng.render(result_set2, "list");
    REQUIRE(named_result.has_value());
    CHECK(*named_result == "[Alice][Bob]");
    sqlite3_finalize(stmt);
  }
}

TEST_CASE("runtime_engine API parity", "[sqlite3]") {
  using row_t = injamm::sqlite3::sqlite3_row_view;
  using eng_t = injamm::sqlite3::runtime_engine<row_t>;

  static_assert(!std::is_default_constructible_v<eng_t>);
  static_assert(std::is_copy_constructible_v<eng_t>);
  static_assert(std::is_move_constructible_v<eng_t>);
  static_assert(std::is_copy_assignable_v<eng_t>);
  static_assert(std::is_move_assignable_v<eng_t>);
  static_assert(std::is_nothrow_move_constructible_v<eng_t>);
  static_assert(std::is_nothrow_move_assignable_v<eng_t>);
  static_assert(noexcept(std::declval<eng_t const&>().disassemble()));
  static_assert(noexcept(std::declval<eng_t const&>().disassemble()) ==
                noexcept(std::declval<injamm::engine<row_t> const&>().disassemble()));

  test_db db;
  sqlite3_stmt* stmt = prepare(db, "SELECT name FROM users WHERE id = 1");
  REQUIRE(sqlite3_step(stmt) == SQLITE_ROW);
  auto row = row_t{stmt};

  // 名前付き partial の単独描画
  auto greet = injamm::make_partial<row_t>("greet", "Hello {{name}}!");
  auto p_eng = eng_t("{{> greet}}", std::vector<injamm::detail::partial_entry>{std::move(greet)});
  auto p_res = p_eng.render(row, "greet");
  REQUIRE(p_res.has_value());
  CHECK(*p_res == "Hello Alice!");
  auto p_missing = p_eng.render(row, "missing");
  REQUIRE_FALSE(p_missing.has_value());
  CHECK(p_missing.error().ec == injamm::error_code::unknown_key);

  // ストリーミング出力 (Sink / callback_sink)
  sqlite3_stmt* rows_stmt = prepare(db, "SELECT name FROM users ORDER BY id");
  auto rs = injamm::sqlite3::sqlite3_result{rows_stmt};
  auto row_eng = injamm::sqlite3::runtime_engine<injamm::sqlite3::sqlite3_result>("{{#.}}{{name}};{{/.}}");
  std::string streamed;
  injamm::callback_sink sink([&](std::string_view chunk) { streamed.append(chunk); }, 4);
  auto s_res = row_eng.render(rs, sink);
  REQUIRE(s_res.has_value());
  sink.flush();
  CHECK(streamed == "Alice;Bob;");

  // partial のストリーミング出力
  std::string partial_streamed;
  injamm::callback_sink psink([&](std::string_view chunk) { partial_streamed.append(chunk); }, 2);
  auto ps_res = p_eng.render(row, "greet", psink);
  REQUIRE(ps_res.has_value());
  psink.flush();
  CHECK(partial_streamed == "Hello Alice!");

  // プリコンパイル済みバイトコードからの構築と検査 API
  auto bc = injamm::detail::bc_compile<row_t>("Hi {{name}}");
  eng_t from_bc(std::move(bc));
  auto bc_res = from_bc.render(row);
  REQUIRE(bc_res.has_value());
  CHECK(*bc_res == "Hi Alice");
  CHECK_FALSE(from_bc.disassemble().empty());
  CHECK(from_bc.get_bytecode().error.ec == injamm::error_code::none);
  CHECK_FALSE(from_bc.get_bytecode().instructions.empty());

  // last_size_ ヒントを含むコピー/ムーブ
  auto check_hi = [&](eng_t const& e) {
    auto r = e.render(row);
    REQUIRE(r.has_value());
    CHECK(*r == "Hi Alice");
  };
  auto copied = from_bc;
  check_hi(copied);
  auto moved = std::move(copied);
  check_hi(moved);
  eng_t assigned("x");
  assigned = from_bc;
  check_hi(assigned);
  auto const& self_copy = assigned;
  assigned = self_copy;
  check_hi(assigned);
  eng_t move_assigned("y");
  move_assigned = std::move(assigned);
  check_hi(move_assigned);
  auto& self_move = move_assigned;
  move_assigned = std::move(self_move);
  check_hi(move_assigned);

  // DAG の重複呼び出しも検証できる
  auto dag_bc = injamm::detail::bc_compile<row_t>(
      "{{#partialdef leaf}}L{{/partialdef}}{{> leaf}}{{> leaf}}");
  injamm::sqlite3::runtime_engine<row_t> dag_eng(std::move(dag_bc));
  auto dag_res = dag_eng.render(row);
  REQUIRE(dag_res.has_value());
  CHECK(*dag_res == "LL");

  // プリコンパイル済みバイトコードに含まれる partial の正規化と単独描画
  using result_t = injamm::sqlite3::sqlite3_result;
  auto bc_partial = injamm::detail::bc_compile<result_t>(
      "{{#partialdef item}}[{{name}}]{{/partialdef}}{{#.}}{{> item}}{{/.}}");
  auto part_eng = injamm::sqlite3::runtime_engine<result_t>(std::move(bc_partial));
  sqlite3_stmt* part_stmt = prepare(db, "SELECT name FROM users ORDER BY id");
  auto part_rs = result_t{part_stmt};
  auto part_res = part_eng.render(part_rs);
  REQUIRE(part_res.has_value());
  CHECK(*part_res == "[Alice][Bob]");
  sqlite3_finalize(part_stmt);

  auto bc_local = injamm::detail::bc_compile<result_t>(
      "{{#partialdef item local}}[{{name}}]{{/partialdef}}{{#.}}{{> item}}{{/.}}");
  auto local_eng = injamm::sqlite3::runtime_engine<result_t>(std::move(bc_local));
  sqlite3_stmt* local_stmt = prepare(db, "SELECT name FROM users ORDER BY id");
  auto local_rs = result_t{local_stmt};
  auto local_missing = local_eng.render(local_rs, "item");
  REQUIRE_FALSE(local_missing.has_value());
  CHECK(local_missing.error().ec == injamm::error_code::unknown_key);
  CHECK_FALSE(local_rs.started_);
  sqlite3_finalize(local_stmt);

  sqlite3_finalize(rows_stmt);
  sqlite3_finalize(stmt);
}

