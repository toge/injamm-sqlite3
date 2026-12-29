#pragma once

#include <injamm/sqlite3/concept.hpp>
#include <glaze/forward.hpp>
#include <sqlite3.h>
#include <array>
#include <cassert>
#include <charconv>
#include <cstddef>
#include <iterator>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace injamm::sqlite3 {

// 1 行の sqlite3 ステートメントを、キー（列名）で文字列値へアクセスできるビューとしてラップ
// 内部で列名→index のキャッシュを持ち、TEXT 列は sqlite の内部バッファを
// string_view で直接参照することでヒープ確保を回避する。
struct sqlite3_row_view {
  sqlite3_stmt* stmt_ = nullptr;
  // sqlite3_result から共有される列名キャッシュ（所有は result 側）
  std::vector<std::string_view> const* shared_names_ = nullptr;
  // 単独利用時のローカルキャッシュ（最初の find で構築、行ごとに 1 回）
  mutable std::vector<std::string_view> local_names_;
  mutable int local_ncols_ = -1;
  // INTEGER/FLOAT を文字列化するリングバッファ（行ごとに独立、直近 4 値を保持）。
  // 同一行の比較式で 2 列以上を同時参照しても上書きされない。
  // 5 値以上を同時に保持すると古い string_view から順に上書きされる。
  static constexpr std::size_t num_buf_slots = 4;
  mutable std::array<std::array<char, 64>, num_buf_slots> num_buf_{};
  mutable std::size_t next_num_slot_ = 0;

  sqlite3_row_view() = default;
  explicit sqlite3_row_view(sqlite3_stmt* stmt) noexcept : stmt_(stmt) {}
  explicit sqlite3_row_view(sqlite3_stmt* stmt, std::vector<std::string_view> const* shared) noexcept
      : stmt_(stmt), shared_names_(shared) {}

  // 列名 key に対応する値を文字列ビューで返す。見つからなければ空ビューを返す。
  // TEXT は sqlite 内部バッファを直接参照、INTEGER/FLOAT は to_chars で
  // リングバッファに書き出して返す。
  // NULL と BLOB（およびその他型）は空ビューを返す。
  std::string_view find(const std::string_view key) const {
    if (!stmt_) return {};
    int idx = -1;
    // --- 列インデックス解決（キャッシュ利用） ---
    if (shared_names_) {
      // 共有キャッシュ（sqlite3_result 経由）: O(n) 線形探索だが
      // sqlite3_column_name の C 呼び出しは発生しない
      for (int i = 0; i < static_cast<int>(shared_names_->size()); ++i) {
        if ((*shared_names_)[i] == key) {
          idx = i;
          break;
        }
      }
    } else {
      // ローカルキャッシュ（単一行利用時）
      if (local_ncols_ == -1) {
        int const ncols = sqlite3_column_count(stmt_);
        local_names_.clear();
        local_names_.reserve(static_cast<std::size_t>(ncols));
        for (int i = 0; i < ncols; ++i) {
          auto* n = sqlite3_column_name(stmt_, i);
          local_names_.emplace_back(n ? std::string_view{n} : std::string_view{});
        }
        // 途中で確保失敗しても再試行できるよう、完成後に列数を確定する
        local_ncols_ = ncols;
      }
      for (int i = 0; i < local_ncols_; ++i) {
        if (local_names_[i] == key) {
          idx = i;
          break;
        }
      }
    }
    if (idx == -1) return {};
    auto t = sqlite3_column_type(stmt_, idx);
    auto format_num = [&](auto val) -> std::string_view {
      auto& buf = num_buf_[next_num_slot_];
      next_num_slot_ = (next_num_slot_ + 1) % num_buf_slots;
      auto [p, ec] = std::to_chars(buf.data(), buf.data() + buf.size(), val);
      if (ec != std::errc{}) {
        return {};
      }
      return std::string_view{buf.data(), static_cast<std::size_t>(p - buf.data())};
    };
    switch (t) {
      case SQLITE_INTEGER:
        return format_num(sqlite3_column_int64(stmt_, idx));
      case SQLITE_FLOAT:
        return format_num(sqlite3_column_double(stmt_, idx));
      case SQLITE_TEXT: {
        auto text = sqlite3_column_text(stmt_, idx);
        auto len = sqlite3_column_bytes(stmt_, idx);
        if (!text) return {};
        return std::string_view{reinterpret_cast<const char*>(text), static_cast<std::size_t>(len)};
      }
      case SQLITE_NULL:
      case SQLITE_BLOB:
      default:
        return {};
    }
  }
};

// 複数行のクエリ結果を、sqlite3_row_view を要素とする範囲for文対応のコレクションとしてラップ
// 列名キャッシュをクエリ単位で 1 回だけ構築し、各行の row_view に共有する
struct sqlite3_result {
  sqlite3_stmt* stmt_ = nullptr;
  mutable bool started_ = false;
  // 最後の sqlite3_step 戻り値（未実行時は SQLITE_OK）
  mutable int last_rc_ = SQLITE_OK;
  // 列名キャッシュ（クエリ単位で共有、遅延構築）
  mutable std::vector<std::string_view> col_names_;
  mutable bool col_names_cached_ = false;

  explicit sqlite3_result(sqlite3_stmt* stmt) noexcept : stmt_(stmt), started_(false) {}
  // 単一パス前方カーソルの二重反復を防ぐためコピー禁止（ムーブのみ許可）。
  // 注意: begin() で取得した iterator / 行ビューはムーブ元の last_rc_ / col_names_ を
  // 参照するため、begin() 後にムーブすると無効化される（ムーブ後は使用しないこと）。
  sqlite3_result(sqlite3_result const&) = delete;
  sqlite3_result& operator=(sqlite3_result const&) = delete;
  sqlite3_result(sqlite3_result&& o) noexcept
      : stmt_(std::exchange(o.stmt_, nullptr)),
        started_(std::exchange(o.started_, false)),
        last_rc_(std::exchange(o.last_rc_, SQLITE_OK)),
        col_names_(std::move(o.col_names_)),
        col_names_cached_(std::exchange(o.col_names_cached_, false)) {}
  sqlite3_result& operator=(sqlite3_result&& o) noexcept {
    if (this == &o) {
      return *this;
    }
    stmt_ = std::exchange(o.stmt_, nullptr);
    started_ = std::exchange(o.started_, false);
    last_rc_ = std::exchange(o.last_rc_, SQLITE_OK);
    col_names_ = std::move(o.col_names_);
    col_names_cached_ = std::exchange(o.col_names_cached_, false);
    return *this;
  }

  // 最後の sqlite3_step ステータスを返す（SQLITE_OK / SQLITE_ROW / SQLITE_DONE / エラーコード）
  [[nodiscard]] int last_rc() const noexcept { return last_rc_; }

  // sqlite3_step が SQLITE_ERROR 等のエラーを返したか
  [[nodiscard]] bool has_error() const noexcept {
    return last_rc_ != SQLITE_OK && last_rc_ != SQLITE_ROW && last_rc_ != SQLITE_DONE;
  }

  // 列名キャッシュを取得（必要なら構築）
  std::vector<std::string_view> const* col_names_ptr() const {
    if (!col_names_cached_) {
      if (!stmt_) return &col_names_;
      col_names_.clear();
      int n = sqlite3_column_count(stmt_);
      col_names_.reserve(static_cast<std::size_t>(n));
      for (int i = 0; i < n; ++i) {
        auto* nm = sqlite3_column_name(stmt_, i);
        col_names_.emplace_back(nm ? std::string_view{nm} : std::string_view{});
      }
      col_names_cached_ = true;
    }
    return &col_names_;
  }

  // 反復要素の型（1 行ビュー）
  using value_type = sqlite3_row_view;

  struct sentinel {};
  struct iterator {
    using value_type = sqlite3_row_view;
    using difference_type = std::ptrdiff_t;
    using pointer = sqlite3_row_view const*;
    using reference = sqlite3_row_view const&;
    using iterator_category = std::input_iterator_tag;
    using iterator_concept = std::input_iterator_tag;

    sqlite3_stmt* stmt_ = nullptr;
    int rc_ = SQLITE_DONE;
    sqlite3_row_view current_;
    int* last_rc_ptr_ = nullptr;

    iterator() = default;
    iterator(sqlite3_stmt* stmt, int rc, sqlite3_row_view cur, int* last_rc_ptr = nullptr) noexcept
        : stmt_(stmt), rc_(rc), current_(std::move(cur)), last_rc_ptr_(last_rc_ptr) {}

    iterator& operator++() noexcept {
      if (!stmt_) {
        rc_ = SQLITE_DONE;
        if (last_rc_ptr_) {
          *last_rc_ptr_ = rc_;
        }
        return *this;
      }
      // 終端・エラー到達後は sqlite3_step を再実行せず last_rc_ を維持する
      if (rc_ != SQLITE_ROW) {
        return *this;
      }
      rc_ = sqlite3_step(stmt_);
      if (last_rc_ptr_) {
        *last_rc_ptr_ = rc_;
      }
      // 行が変わっても stmt_ と current_ の共有キャッシュ参照は同一なので、数値バッファのスロット位置だけ戻す
      current_.next_num_slot_ = 0;
      return *this;
    }
    // 単一パス前方カーソルのため旧行を保持できず、*it++ は提供しない（void 返却）。
    // 行を参照する場合は *it で読んでから ++it する。
    void operator++(int) noexcept { ++*this; }
    sqlite3_row_view const& operator*() const noexcept { return current_; }
    bool operator==(const sentinel) const noexcept { return rc_ != SQLITE_ROW; }
  };

  iterator begin() const {
    // sqlite3_result は前方専用カーソルのため begin() は 1 回しか呼べない。
    // 2 回目の呼び出しは使用側の誤りであるため、デバッグビルドでトラップする。
    assert(!started_ && "sqlite3_result::begin() called twice; forward-only cursor cannot be rewound");
    started_ = true;
    if (!stmt_) {
      last_rc_ = SQLITE_DONE;
      return iterator{nullptr, SQLITE_DONE, sqlite3_row_view{nullptr, &col_names_}, &last_rc_};
    }
    auto* names = col_names_ptr();
    last_rc_ = sqlite3_step(stmt_);
    return iterator{stmt_, last_rc_, sqlite3_row_view{stmt_, names}, &last_rc_};
  }
  sentinel end() const noexcept { return {}; }
};

} // namespace injamm::sqlite3

namespace glz {

// sqlite3_result は前方専用カーソルであり、glaze の自動 range シリアライズ対象から外す
template <>
struct meta<injamm::sqlite3::sqlite3_result> {
  static constexpr bool custom_write = true;
  static constexpr bool custom_read = true;
};

} // namespace glz

namespace injamm::detail {

// sqlite3_result は前方専用のワンパスカーソル（begin() は 1 回のみ）として扱う
template <>
inline constexpr bool is_single_pass_range_v<injamm::sqlite3::sqlite3_result> = true;

} // namespace injamm::detail
