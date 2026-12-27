#pragma once

#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>
#include <injamm/bytecode.hpp>
#include <injamm/bytecode_debug.hpp>
#include <injamm/bytecode_exec.hpp>
#include <injamm/bytecode_compile.hpp>
#include <injamm/engine.hpp>
#include <injamm/sqlite3/config.hpp>
#include <injamm/sqlite3/concept.hpp>
#include <injamm/sqlite3/executor.hpp>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace injamm::sqlite3 {

// sqlite3 の行ビュー/結果セット向けランタイムレンダリングエンジン。
// T はキーアクセス可能、または（要素がキーアクセス可能な）前方反復可能コンテナ。
// 本体 injamm::engine<T> の API に追従する。
template <class T>
  requires runtime_field_accessible<T> || (forward_iterable<T> && runtime_field_accessible<typename T::value_type>)
class runtime_engine {
  injamm::detail::bytecode bc_;
  // 前回レンダリングの出力サイズ（次回 reserve のヒント。relaxed で十分）
  mutable std::atomic<std::size_t> last_size_{0};

  // 名前付き partial のバイトコードを解決する（local は対象外）
  [[nodiscard]] expected<injamm::detail::bytecode const*> find_partial(std::string_view partial_name) const {
    if (bc_.error.ec != error_code::none) {
      return std::unexpected(bc_.error);
    }
    auto const it = std::find_if(bc_.partial_entries.begin(), bc_.partial_entries.end(),
                                 [&](auto const& e) { return !e.local && e.name == partial_name; });
    if (it == bc_.partial_entries.end()) {
      return std::unexpected(error_ctx{0, error_code::unknown_key, "unknown partial"});
    }
    if (!it->bc) {
      return std::unexpected(error_ctx{0, error_code::syntax_error, "partial body not compiled"});
    }
    if (auto r = validate_called_partials(*it->bc); !r) {
      return std::unexpected(r.error());
    }
    return it->bc.get();
  }

  // 実行前に、呼び出される partial のコンパイルエラーを検出する（部分出力を防ぐ）
  [[nodiscard]] expected<void> validate_called_partials(injamm::detail::bytecode const& bc, int depth = 0) const {
    if (bc.error.ec != error_code::none) {
      return std::unexpected(bc.error);
    }
    if (depth > injamm::detail::bytecode::max_partial_scope_depth) {
      return std::unexpected(error_ctx{0, error_code::syntax_error, "partial nesting too deep"});
    }
    for (auto const& instr : bc.instructions) {
      if (instr.op != injamm::detail::bc_opcode::call_partial) continue;
      if (instr.operand >= bc.partial_entries.size()) {
        return std::unexpected(error_ctx{0, error_code::syntax_error});
      }
      auto const& entry = bc.partial_entries[instr.operand];
      if (!entry.bc) {
        return std::unexpected(error_ctx{0, error_code::syntax_error});
      }
      if (auto r = validate_called_partials(*entry.bc, depth + 1); !r) {
        return std::unexpected(r.error());
      }
    }
    return {};
  }

public:
  runtime_engine() = delete;

  // atomic メンバによる暗黙削除を避けるためコピー/ムーブを明示定義（ヒントは引き継ぐ）
  runtime_engine(runtime_engine const& o) : bc_(o.bc_), last_size_(o.last_size_.load(std::memory_order_relaxed)) {}
  runtime_engine(runtime_engine&& o) noexcept : bc_(std::move(o.bc_)), last_size_(o.last_size_.load(std::memory_order_relaxed)) {}
  runtime_engine& operator=(runtime_engine const& o) {
    bc_ = o.bc_;
    last_size_.store(o.last_size_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
  }
  runtime_engine& operator=(runtime_engine&& o) noexcept {
    bc_ = std::move(o.bc_);
    last_size_.store(o.last_size_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return *this;
  }

  // テンプレートをコンパイルしてバイトコードを構築する
  explicit runtime_engine(const std::string_view tmpl, const bool trim_blocks = false, const bool lstrip_blocks = false)
    : bc_(injamm::detail::bc_compile<T>(tmpl, trim_blocks, lstrip_blocks)) {}

  // ConstMap 経由の @var 展開付き構築 — 本体 engine<T>(tmpl, consts) に追従
  template <class ConstMap>
  explicit runtime_engine(const std::string_view tmpl, ConstMap const& consts, const bool trim_blocks = false,
                          const bool lstrip_blocks = false)
      : bc_(injamm::detail::bc_compile<T>(tmpl, consts, trim_blocks, lstrip_blocks)) {}

  // partial レジストリ付き構築 — 本体 engine<T>(tmpl, partials) に追従 ({{> name}} 用)
  explicit runtime_engine(const std::string_view tmpl, std::vector<injamm::detail::partial_entry> partials,
                          const bool trim_blocks = false, const bool lstrip_blocks = false)
      : bc_(injamm::detail::bc_compile<T>(tmpl, std::move(partials), trim_blocks, lstrip_blocks)) {}

  // プリコンパイル済みバイトコードから構築（デシリアライズ用）
  explicit runtime_engine(injamm::detail::bytecode bc) : bc_(std::move(bc)) {
    if (bc_.error.ec != error_code::none) {
      return;
    }
#if INJAMM_HAS_EXCEPTIONS
    try {
#endif
      injamm::detail::mark_partial_scopes_with(bc_, &injamm::detail::root_may_have_key<T>);
#if INJAMM_HAS_EXCEPTIONS
    } catch (std::bad_alloc const&) {
      bc_.error = error_ctx{.ec = error_code::out_of_memory, .custom_error_message = "Out of memory"};
    }
#endif
  }

  // 値をレンダリングし、結果文字列を返す
  // コンパイルエラー・ランタイムエラー時は unexpected(error_ctx) を返す（例外送出は禁止）
  [[nodiscard]] expected<std::string> render(T const& value) const {
    if (auto err = validate_called_partials(bc_); !err) {
      return std::unexpected(err.error());
    }
    // 前回の実測出力サイズを reserve ヒントとして渡し、レンダリング中の再確保を防ぐ
    auto r = detail::bc_execute(bc_, value, last_size_.load(std::memory_order_relaxed));
    if (r) {
      last_size_.store(r->size(), std::memory_order_relaxed);
    }
    return r;
  }

  // 名前付き partial のみをレンダリングする（HTMX 等の部分更新用）
  [[nodiscard]] expected<std::string> render(T const& value, std::string_view partial_name) const {
    auto const partial = find_partial(partial_name);
    if (!partial) {
      return std::unexpected(partial.error());
    }
    return detail::bc_execute(**partial, value);
  }

  // 値をレンダリングし、out をクリアした上で結果文字列を書き込む（本体 bc_execute_into の仕様）
  // コンパイルエラー時は out を変更せず、ランタイムエラー時も含め unexpected(error_ctx) を返す（例外送出は禁止）
  [[nodiscard]] expected<void> render(T const& value, std::string& out) const {
    if (auto err = validate_called_partials(bc_); !err) {
      return std::unexpected(err.error());
    }
    return detail::bc_execute_into(bc_, value, out);
  }

  // 値を任意の sink にストリーミング出力する（callback_sink 等）
  template <class Sink>
    requires detail::output_sink<Sink> && (!std::same_as<std::remove_cvref_t<Sink>, std::string>)
  [[nodiscard]] expected<void> render(T const& value, Sink& sink) const {
    if (auto err = validate_called_partials(bc_); !err) {
      return std::unexpected(err.error());
    }
    return detail::bc_execute_into_sink(bc_, value, sink);
  }

  // 名前付き partial を任意の sink にストリーミング出力する
  template <class Sink>
    requires detail::output_sink<Sink>
  [[nodiscard]] expected<void> render(T const& value, std::string_view partial_name, Sink& sink) const {
    auto const partial = find_partial(partial_name);
    if (!partial) {
      return std::unexpected(partial.error());
    }
    return detail::bc_execute_into_sink(**partial, value, sink);
  }

  // コンパイル済みバイトコードを可読な形式に逆アセンブルする
  // 本体 injamm::engine<T>::disassemble() と同じ noexcept 仕様。
  // INJAMM_HAS_EXCEPTIONS 有効時は bc_.disassemble() 内で例外を捕捉して空文字列を返す
  // （-fno-exceptions 環境では標準ライブラリの確保失敗時挙動に従う）
  [[nodiscard]] std::string disassemble() const noexcept { return bc_.disassemble(); }

  // 内部バイトコードへの const 参照を取得する
  [[nodiscard]] injamm::detail::bytecode const& get_bytecode() const noexcept { return bc_; }
};

} // namespace injamm::sqlite3
