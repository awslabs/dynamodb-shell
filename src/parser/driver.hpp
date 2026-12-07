// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// driver.hpp — per-parse driver for the reentrant flex + bison C++ parser.
//
// PRIVATE engine header (not installed): it references the reentrant flex
// scanner handle, which must never reach include/ddbsh/. One Driver instance
// backs one Session::parse() or parse_batch() call (or one debug_lex() scan):
// it owns the flex scanner
// handle (via RAII init/destroy), carries the in-progress result and error
// state, tracks scan position for error locations, and never outlives the
// parse. No global
// scanner/parser state exists, so multiple Sessions parse concurrently without
// interference.

#ifndef DDBSH_SRC_PARSER_DRIVER_HPP
#define DDBSH_SRC_PARSER_DRIVER_HPP

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "ddbsh/error.hpp"
#include "ddbsh/statement.hpp"
#include "parser/ast.hpp"

namespace ddbsh::engine {

/// Per-parse state shared between the scanner, the generated parser, and the
/// grammar actions. Constructed and destroyed entirely within one
/// Session::parse() or parse_batch() call, or one debug_lex() scan.
class Driver {
public:
    /// @param input  the whole command text to scan (borrowed for the parse).
    explicit Driver(std::string_view input);
    ~Driver();

    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    /// The outcome of parsing the next statement from the batch.
    enum class Step {
        statement,     ///< a statement was parsed; release_result() yields it
        empty_at_eof,  ///< no statement remained (end of input reached)
        error,         ///< a parse/semantic error was recorded (see error())
    };

    /// Parse the NEXT `;`-terminated statement from the (persistent) scanner,
    /// constructing a fresh bison Parser over it. The scanner survives across
    /// calls, so successive calls walk the batch string statement by statement
    /// until end of input. Resets the per-
    /// statement result/error (but NOT the line/column cursor or the EOF flag,
    /// which stay continuous across the batch). The column matches the
    /// original's, which did not reset it between statements; the original
    /// reset its line to 1 before each statement, so in a multi-line batch a
    /// later statement's error line can differ. Call repeatedly until
    /// `empty_at_eof` or `error`.
    Step parse_next();

    /// Run scanner + parser over the input for a SINGLE statement. Back-compat
    /// shim for Session::parse(): one parse_next() call, treating a terminal
    /// empty parse as the empty statement. On success `result` holds the parsed
    /// Statement; on failure `error` holds the error.
    /// @returns true on success, false on parse/scan failure.
    bool parse();

    // ---- accessors used by the generated parser / grammar actions ----------
    void* scanner() { return scanner_; }
    std::string_view input() const { return input_; }
    std::size_t& scan_offset() { return scan_offset_; }

    /// Record that the scanner reached end of input (set by the lexer's
    /// <<EOF>> rule). Sticky for the batch's lifetime: it lets parse_next()
    /// distinguish a terminal empty parse (stop) from a bare-';' empty
    /// statement mid-batch (continue).
    void mark_eof() { saw_eof_ = true; }
    bool saw_eof() const { return saw_eof_; }

    /// Record the verbatim text of the most recently scanned lexeme and advance
    /// the line/column cursor over it (set by the scanner's YY_USER_ACTION).
    /// Mirrors the original lexer's count() semantics: the cursor
    /// points just past the scanned token, so the error location matches the
    /// original's `[line, col]` (apart from the line, see parse_next()).
    void on_token(const char* text, int length);
    const std::string& last_lexeme() const { return last_lexeme_; }

    /// Assign the next 1-based positional parameter ordinal to a `?` marker
    /// (prepared-statement facility). Counts per statement: parse_next()
    /// resets the counter so each statement in a batch numbers its markers from
    /// 1 in text-appearance order. The grammar's `lee_rhs: '?'` /
    /// `insert_value: '?'` actions call this.
    int next_param_ordinal() { return ++param_count_; }
    /// The number of `?` markers seen in the statement just parsed.
    int param_count() const { return param_count_; }

    // ---- result builders invoked by the grammar actions --------------------
    /// The empty statement (blank / comment-only / bare-';' input).
    void set_empty_result();
    /// Build the parse result from a command node and the EXPLAIN flag.
    void set_result(CommandNode command, bool explain);
    const std::optional<Statement>& result() const { return result_; }

    /// Move the parsed Statement out of the driver (Statement is move-only).
    /// Precondition: parse() returned true, so result_ holds a value.
    Statement release_result() { return std::move(result_.value()); }

    /// Record a parse error. `message` is "syntax error"; this composes the
    /// user string `[line, col] message at <lexeme>` and appends the caret
    /// block when the source line is not empty.
    void set_error(const std::string& message);

    /// Record a SEMANTIC error from a grammar action with a VERBATIM message
    /// (no `[line, col] ... at <lexeme>` framing). Used where the original
    /// emitted a plain logerror from inside a reduction — e.g. SELECT's
    /// "You cannot specify both a ratelimit and a return_consumed_capacity."
    /// The message is reproduced byte-for-byte; the recorded error
    /// makes parse() fail so the statement is rejected.
    void set_semantic_error(std::string message);
    const std::optional<Error>& error() const { return error_; }

private:
    /// Build the compiler-style caret diagnostic for a syntax error: the
    /// offending source line, then a line of indentation (spaces, tabs
    /// preserved for alignment) with a `^` under the first character of the
    /// offending lexeme (column_ - last_lexeme_ length). Returns the empty
    /// string when there is no renderable source line (e.g. empty input), in
    /// which case the caller omits the caret. See set_error().
    std::string build_caret() const;

    std::string_view input_;
    std::size_t scan_offset_ = 0;  ///< byte cursor for the reentrant YY_INPUT
    void* scanner_ = nullptr;      ///< yyscan_t (opaque here; flex type in .cpp)
    std::string last_lexeme_;      ///< verbatim text of the last scanned lexeme
    int line_ = 1;                 ///< 1-based line of the scan cursor
    int column_ = 1;               ///< 1-based column of the scan cursor
    bool saw_eof_ = false;         ///< scanner reached end of input (sticky)
    int param_count_ = 0;          ///< `?` markers in the current statement (reset per statement)
    std::optional<Statement> result_;
    std::optional<Error> error_;
};

}  // namespace ddbsh::engine

#endif  // DDBSH_SRC_PARSER_DRIVER_HPP
