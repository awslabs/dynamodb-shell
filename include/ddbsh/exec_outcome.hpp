// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// exec_outcome.hpp — the structured result of executing a Statement.
//
// Execution produces DATA (ExecOutcome), never pre-formatted bytes; the
// Renderer turns it into the exact golden bytes at the edge. The engine writes
// nothing to any stream.
//
// ExecOutcome (below) is a variant with one alternative per observable shape:
// status tokens, reports, empty input, SELECT rows, INSERT/REPLACE tokens,
// EXPLAIN blocks, bulk UPDATE/UPSERT/DELETE accounting, transaction outcomes
// and read-transaction items, vector search results, and MultiOutcome, the
// buffered form of several fragments.

#ifndef DDBSH_EXEC_OUTCOME_HPP
#define DDBSH_EXEC_OUTCOME_HPP

#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "ddbsh/iddbclient.hpp"

namespace ddbsh {

/// A terse status token line (CONNECT, CREATE, DROP, ALTER, QUIT and the like).
/// `diagnostics` are byte-exact informational lines the CLI writes to STDERR
/// (the on-demand-GSI-ignored message). They are DATA on a success
/// outcome — they do NOT flip the exit code — mirroring the TransactOutcome
/// stderr channel. Empty for every status except that one combined ALTER form.
struct StatusOutcome {
    std::string token;
    std::vector<std::string> diagnostics{};
};

/// The rows of a report that has natural columns (SHOW TABLES, SHOW BACKUPS,
/// SHOW LIMITS), for the opt-in output formats (format.hpp).
/// `columns` is the complete, ordered column list; each row maps a column name
/// to its value and may omit columns (a SHOW TABLES row whose describe failed
/// carries only TableName). `group_end` marks the last row of an API page
/// (one ListTables or ListBackups response); the text-table format prints a
/// box there.
struct ReportTable {
    std::vector<std::string> columns;
    std::vector<ValueMap> rows;
    bool group_end = true;
};

/// A multi-line semi-structured human report: DESCRIBE, SHOW LIMITS,
/// SHOW CREATE TABLE, SHOW TABLES/BACKUPS, DESCRIBE BACKUP. The command builds
/// the lines (report shaping, not I/O); the Renderer joins them.
/// `table` is the same content as rows, set only by the reports with natural
/// columns; the Renderer ignores it, so `lines` alone decides the
/// default output.
struct ReportOutcome {
    std::vector<std::string> lines;
    std::optional<ReportTable> table{};
};

/// Blank-line / comment-only input: renders nothing.
struct EmptyOutcome {};

/// The result of a SELECT: the returned item rows (in service order — the
/// Renderer sorts attribute names alphabetically) plus the totalized
/// consumed capacity, present only when the user asked for it (RETURN CONSUMED
/// CAPACITY). The Renderer emits each non-empty item then the optional
/// `SELECT (table, cu, rcu, wcu)` line. A ratelimit forces the
/// service to return capacity but does NOT populate this field (it is not
/// displayed), matching the original's display gating on the user's returns.
struct SelectOutcome {
    std::vector<ItemRow> items;
    std::optional<ConsumedCapacity> consumed_capacity;
    /// The columns the opt-in output formats show first (format.hpp): for
    /// `SELECT *`, the base table's key attributes, then the index's keys for a
    /// `.index` read; for an explicit projection, the top-level attribute of
    /// each projected path, in the user's order, without duplicates. The
    /// Renderer ignores it. Empty when unknown.
    std::vector<std::string> column_hint{};
};

/// The result of a SELECT … NEAREST <n> TO [ … ] on a vector index
/// (SearchVectors). Each row is a returned item plus its
/// similarity Score; the Renderer emits `show_item(item) score <n>` per row
/// (`score <n>` alone for an empty item; the score as a trailing annotation
/// OUTSIDE the item braces so it never collides with a real attribute name).
/// Service order is similarity order and is preserved.
/// `vector_capacity` is populated only when the user asked (RETURN CONSUMED
/// CAPACITY); the Renderer then appends a vector-capacity summary line.
struct VectorSearchOutcome {
    struct Row {
        ItemRow item;
        double score = 0.0;
    };
    std::vector<Row> rows;
    std::optional<VectorConsumedCapacity> vector_capacity;
};

/// The result of an INSERT / REPLACE: one status token per row written (a
/// multi-row `VALUES (..),(..)` emits one `INSERT`/`REPLACE` line per row, in
/// order). One `CInsertCommand` backs both verbs in the original, so `tokens`
/// holds the already-chosen verb string ("INSERT" or "REPLACE") once per row;
/// the Renderer emits each on its own line. The executor emits one
/// WriteOutcome, with one token, as each row's write succeeds; the buffering
/// Session::execute(stmt) wraps several in a MultiOutcome.
struct WriteOutcome {
    std::vector<std::string> tokens;
    /// Parallel to `tokens`: the RETURN VALUES payload for row i, set only when
    /// the write requested RETURN VALUES (REPLACE ALL_OLD — INSERT forces NONE).
    /// Empty (the common case) => byte-identical to a plain per-row token line.
    /// When non-empty it is the same length as `tokens`; the Renderer emits
    /// `token: show_item(item)` for a present entry, else just `token`
    /// (insert.cpp: `printf("%s: %s\n", op, show_item(...))` vs `printf("%s\n")`).
    std::vector<std::optional<ItemRow>> items{};
};

/// One serialized DynamoDB API request in an EXPLAIN block.
/// `api_name` is the operation the request is wrapped in (e.g.
/// "GetItem", "Query", "Scan", "PutItem", "CreateTable", "DescribeTable").
/// `body` is the client's raw serialized request (the SDK's SerializePayload()
/// for AwsDDBClient, the wire codec for WireClient; tab-indented JSON) — the
/// serialization contract, produced at the adapter where the request is built;
/// the engine never inspects it.
/// `format` selects the Renderer transform the original applied for that call:
///   * `pretty`  — explain_string (tab -> 3 spaces): the multi-line
///     `ApiName({\n   "k":   "v"\n})` block used for most requests.
///   * `compact` — strip_newlines (newlines+tabs -> a single line, `:\t` ->
///     `: `): the one-line form the original emitted for DescribeTable and
///     DescribeTimeToLive via CDescribeHelper (describe_helper.cpp).
/// Keeping the body raw lets the Renderer own the transform (unit-testable with
/// a hand-built block, no SDK).
struct ExplainBlock {
    enum class Format { pretty, compact };
    std::string api_name;
    std::string body;
    Format format = Format::pretty;
};

/// EXPLAIN <command>: the serialized API request(s) the command WOULD issue,
/// rendered instead of executed. Blocks are emitted in call order,
/// each as `ApiName(<formatted body>)\n`. `trailing_status` carries a status
/// token the original prints even in EXPLAIN mode: CREATE TABLE's run() prints
/// "CREATE" OUTSIDE the explain branch (create_table.cpp), so EXPLAIN CREATE
/// emits the CreateTable block AND the CREATE token; the other commands
/// leave it nullopt (EXPLAIN DROP prints only DeleteTable — its DROP
/// token lives in the non-explain branch, drop_table.cpp).
struct ExplainOutcome {
    std::vector<ExplainBlock> blocks;
    std::optional<std::string> trailing_status;
};

/// The result of a bulk UPDATE / UPSERT / DELETE: the `(n read, m modified,
/// k ccf)` accounting line the original prints for every such command
/// (update.cpp / delete.cpp). `read` counts items enumerated by the Query/Scan
/// (0 on the single-conditional-write path), `modified` counts successful
/// writes, and `ccf` counts conditional-check failures (a mismatch is DATA, not
/// an error). The executors leave `consumed_capacity` nullopt (the consumed
/// capacity they receive feeds only the rate limiter), and the Renderer does
/// not read it. The Renderer emits
/// `"<VERB> (<read> read, <modified> modified, <ccf> ccf)\n"`.
struct BulkWriteOutcome {
    enum class Verb { update, upsert, del };
    Verb verb = Verb::update;
    long read = 0;
    long modified = 0;
    long ccf = 0;
    std::optional<ConsumedCapacity> consumed_capacity;
    /// RETURN VALUES payloads, in processing order (one per successful write
    /// that returned attributes). Set only when the command requested RETURN
    /// VALUES; empty otherwise, so the output is then just the accounting line.
    /// The Renderer emits each as `show_item(item)` BEFORE the accounting line,
    /// matching the original's unsorted emission order (items during the
    /// per-item loop, the `(n read, m modified, k ccf)` status after), and
    /// `-s`-stable because `'U'`/`'D'` sort above `'{'`
    /// (update.cpp/delete.cpp).
    std::vector<ItemRow> returned_items{};
    /// A streaming fragment that carries RETURN VALUES items only. A bulk
    /// UPDATE/UPSERT/DELETE with RETURN VALUES on the Query/Scan path emits one
    /// partial fragment per returned item, as soon as its write succeeds, then
    /// the final (non-partial) fragment with the accounting line. The Renderer
    /// renders a partial fragment's items and no accounting line. The counts of
    /// a partial fragment are not meaningful. The buffering
    /// Session::execute(stmt) folds the partial fragments into the final one,
    /// so it still returns one BulkWriteOutcome with every returned item.
    bool partial = false;
};

struct MultiOutcome;  // defined below (recursive variant member)

/// A transaction that did NOT return items: a terminal status (`ABORT`) plus
/// optional stderr diagnostics. Read-transaction SUCCESS renders items via
/// TransactReadOutcome and write-transaction SUCCESS renders `COMMIT` via
/// StatusOutcome — so this arm carries the ABORT cases:
///   * pre-flight abort (ROLLBACK terminator, a non-reducible inner SELECT, or
///     an inner write lacking a full key): emitted as success data, exit 0; and
///   * a failed transaction call (for example a service cancellation):
///     emitted via the sink THEN the executor returns the
///     composed "Transaction failed. ..." Error (exit nonzero) — the ABORT
///     token on stdout precedes the CLI's stderr error render.
/// `diagnostics` are byte-exact messages the CLI writes to STDERR (the
/// message saying why an inner SELECT cannot be used); the `token` (`ABORT`)
/// goes to STDOUT.
/// The golden harness captures both streams merged and -s sorts them, so
/// itxt-2's two lines match while a real terminal still separates them.
struct TransactOutcome {
    std::string token = "ABORT";           ///< currently always ABORT
    std::vector<std::string> diagnostics;  ///< stderr lines (may be empty)
};

/// The result of a successful read transaction (TransactGetItems): one row per
/// Get, in request order. Unlike SelectOutcome — which filters empty items to
/// match the original's `show_items` for a SELECT — a read transaction renders
/// EVERY response, including misses: the original's `CTransactReadCommand::run`
/// loop does `printf("%s\n", show_item(item))` unconditionally, and
/// `show_item` of an empty map returns "" (select_helper.cpp), so a missing
/// item prints as a blank line. Preserving the positional, one-line-per-Get
/// output (blank line for a miss) is the fidelity contract; a
/// read transaction does not totalize/display consumed capacity (the original's
/// transact-read run() never does), so there is no capacity field here.
struct TransactReadOutcome {
    std::vector<ItemRow> items;  ///< one per Get, request order; a miss -> blank line
};

/// Discriminated union over the observable shapes a command produces.
/// `MultiOutcome` carries several fragments emitted by ONE statement (e.g. a
/// multi-row INSERT) in production order; it is the buffering form of the
/// streaming OutcomeSink.
using ExecOutcome = std::variant<StatusOutcome, ReportOutcome, EmptyOutcome, SelectOutcome,
                                 WriteOutcome, ExplainOutcome, BulkWriteOutcome, TransactOutcome,
                                 TransactReadOutcome, VectorSearchOutcome, MultiOutcome>;

/// Carries >1 fragment produced by one statement, in production order (e.g. a
/// multi-row INSERT emits one WriteOutcome per row). The buffering
/// Session::execute(stmt) wraps multiple sink-emitted fragments in a
/// MultiOutcome; the Renderer concatenates render(part) in order. The
/// `std::vector<ExecOutcome>` member is legal while ExecOutcome is incomplete
/// (the std::vector incomplete-type allowance, gcc/libstdc++ C++23).
struct MultiOutcome {
    std::vector<ExecOutcome> parts;
};

// NOTE: the former free function `std::vector<ItemRow> items(const
// ExecOutcome&)` was removed — it was an embedding convenience superseded by
// the ddbsh::Connection / Results / Row / Cell surface (ddbsh/connection.hpp),
// which hides the variant dig behind a typed, null-aware row/column API. The
// ExecOutcome variant remains the engine SPI the Connection layer and the CLI
// drive internally.

}  // namespace ddbsh

#endif  // DDBSH_EXEC_OUTCOME_HPP
