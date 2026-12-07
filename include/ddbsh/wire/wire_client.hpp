// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// wire_client.hpp — an IDDBClient that drives the SDK-free ddbsh-wire codec
// over a Transport.
//
// WireClient is the SDK-free counterpart to ddbsh::aws::AwsDDBClient: where the
// AWS client translates each op through the AWS SDK, WireClient serializes it
// to AWS-JSON-1.0 (wire::serialize), sends it through a Transport
// (transport.hpp), and parses the response (wire::parse_*). The browser
// (Emscripten) engine target constructs a WireClient over the JS SDK bridge
// Transport (web/js_sdk_transport.hpp), and the Python package over its
// PyTransport (python/src/bindings.cpp); each drives a ddbsh::Session with it —
// no AWS SDK for C++, no terminal.
//
// SCOPE. The full IDDBClient surface is implemented SDK-free: the six
// data-plane ops, the control plane (create/drop/alter table, the
// describe family, show-limits/tables, backup/restore), transactions, vector
// search, the two table waiters, and explain_request for every ExplainRequest
// alternative. list_tables pages internally (the AWS adapter's paging loop
// reproduced over the transport); list_tables_page and list_backups return one
// page per call, and the SHOW TABLES / SHOW BACKUPS executors drive the cursor.
// Five ops (the two transactions, UpdateTable, UpdateTimeToLive,
// UpdateContinuousBackups) re-wrap a mapped Error in the adapter's composed
// failure message.
//
// Ownership: WireClient borrows the Transport&, exactly as Session borrows
// IDDBClient& — the embedder guarantees the transport outlives the client. No
// owning raw pointer crosses the boundary.

#ifndef DDBSH_WIRE_WIRE_CLIENT_HPP
#define DDBSH_WIRE_WIRE_CLIENT_HPP

#include <atomic>
#include <chrono>
#include <random>
#include <string>
#include <string_view>

#include "ddbsh/iddbclient.hpp"
#include "ddbsh/wire/transport.hpp"

namespace ddbsh::wire {

/// A serialized DynamoDB request (operation + body). Defined in codec.hpp;
/// forward-declared here so the private round_trip helper can take it by
/// reference without the header depending on the full codec surface.
struct WireRequest;

/// An IDDBClient backed by the SDK-free ddbsh-wire codec and a Transport.
class WireClient : public ddbsh::IDDBClient {
public:
    /// @param transport  the wire backend; must outlive this client (borrowed).
    explicit WireClient(Transport& transport) : transport_(transport) {}

    // ---- connect: record state, notify the transport (no API call) ---------
    // Records region/endpoint so a CLI/embedder prompt hint can read it, then
    // forwards them to Transport::on_connect so a backend-bound transport (the
    // browser and Python editions') can re-target, and returns that result. The default
    // on_connect succeeds; the Session ignores the result either way (the
    // original's reconnect was non-fatal).
    Result<void> connect(const std::string& region, const std::string& endpoint) override;

    // ---- data-plane ops (fully implemented: serialize -> send -> parse) ----
    Result<GetItemOut> get_item(const GetItemIn& in) override;
    Result<QueryOut> query(const QueryIn& in) override;
    Result<ScanOut> scan(const ScanIn& in) override;
    Result<PutItemOut> put_item(const PutItemIn& in) override;
    Result<UpdateItemOut> update_item(const UpdateItemIn& in) override;
    Result<DeleteItemOut> delete_item(const DeleteItemIn& in) override;

    // ---- SDK-free EXPLAIN for every ExplainRequest alternative -------------
    // Returns serialize(x).body for every alternative — byte-proven == the SDK's
    // SerializePayload by the differential gate, whose corpus covers every
    // serializable op. No alternative returns not_implemented. The one
    // fallible arm, RestoreToPitrIn, validates the restore timestamp via
    // iso8601_to_epoch first and returns the adapter's exact
    // "Invalid restore timestamp: …" invalid_argument Error before serializing.
    Result<std::string> explain_request(const ExplainRequest& req) override;

    // ---- control plane / backup-restore / transactions / waiters -----------
    Result<CreateTableOut> create_table(const CreateTableIn&) override;
    Result<UpdateTableOut> update_table(const UpdateTableIn&) override;
    Result<UpdateTimeToLiveOut> update_time_to_live(const UpdateTimeToLiveIn&) override;
    Result<UpdateContinuousBackupsOut> update_continuous_backups(
        const UpdateContinuousBackupsIn&) override;
    Result<CreateBackupOut> create_backup(const CreateBackupIn&) override;
    Result<DeleteBackupOut> delete_backup(const DeleteBackupIn&) override;
    Result<DescribeBackupOut> describe_backup(const DescribeBackupIn&) override;
    Result<RestoreFromBackupOut> restore_table_from_backup(const RestoreFromBackupIn&) override;
    Result<RestoreToPitrOut> restore_table_to_point_in_time(const RestoreToPitrIn&) override;
    Result<DescribeLimitsOut> describe_limits(const DescribeLimitsIn&) override;
    Result<ListBackupsOut> list_backups(const ListBackupsIn&) override;
    Result<DeleteTableOut> delete_table(const DeleteTableIn&) override;
    Result<ListTablesOut> list_tables(const ListTablesIn&) override;
    Result<ListTablesPageOut> list_tables_page(const ListTablesPageIn&) override;
    Result<DescribeTableOut> describe_table(const DescribeTableIn&) override;
    Result<SearchVectorsOut> search_vectors(const SearchVectorsIn&) override;
    Result<TransactGetItemsOut> transact_get_items(const TransactGetItemsIn&) override;
    Result<TransactWriteItemsOut> transact_write_items(const TransactWriteItemsIn&) override;
    Result<TimeToLiveOut> describe_time_to_live(const DescribeTimeToLiveIn&) override;
    Result<ContinuousBackupsOut> describe_continuous_backups(
        const DescribeContinuousBackupsIn&) override;
    Result<TableReplicaAutoScalingOut> describe_table_replica_auto_scaling(
        const DescribeTableReplicaAutoScalingIn&) override;
    Result<void> wait_for_table_active(const std::string& table_name) override;
    Result<void> wait_for_table_gone(const std::string& table_name) override;

    // ---- SHOW CONNECTION descriptor ----------------------------------------
    // Reports the wire composition: the Transport's descriptor (its kind +
    // backend binding). The engine's SHOW CONNECTION arm prefixes the library
    // version and the session region/endpoint; this contributes the transport
    // half.
    std::string connection_descriptor() const override;

    // ---- retry notification ------------------------------------------------
    // send_retrying raises one RetryEvent per retry it decides to make, after
    // computing the backoff and before sleeping it. The waiters' DescribeTable
    // polls are not retries and raise none. Borrowed pointer; nullptr clears.
    // Safe to call from another thread while a request is retrying; it does
    // not wait for an on_retry call already running (retry_event.hpp).
    void set_retry_observer(RetryObserver* observer) override;

protected:
    /// The backoff sleep, shared by the two table waiters and the retry path.
    /// Default: emscripten_sleep under Asyncify (so the browser event loop keeps
    /// turning and the transport's fetch makes progress),
    /// std::this_thread::sleep_for on the host. This method is WireClient's
    /// only platform-specific code (its `#if`, plus the matching conditional
    /// include of <emscripten/emscripten.h> in wire_client.cpp). A
    /// test overrides it to a no-op so the waiter and retry loops run instantly
    /// (no real sleep in CI).
    virtual void backoff_sleep(std::chrono::milliseconds interval);

    /// A uniform random fraction in [0, 1) for full-jitter backoff.
    /// Default: a per-instance mt19937_64 seeded once from random_device. A test
    /// overrides it (e.g. to a constant) so retry timing — and thus attempt
    /// counts — is deterministic. Per-instance (no global state): the engine may
    /// run multiple sessions concurrently.
    virtual double jitter_unit();

    /// Retry attempt cap: 1 initial attempt + (cap - 1) retries. The default 11
    /// (10 retries) is the wire path's own budget, chosen so that
    /// an embedder of the SDK-free wire path rides out a burst of throttling or
    /// transient errors before it reports one. With retry_delay's backoff (a
    /// 50 ms ceiling doubling to a 1000 ms cap, full jitter), the 10 waits sum
    /// to at most 6.55 s. It is not the AWS SDK's budget: the SDK-backed CLI
    /// retries with the SDK's own strategy, whose attempt count depends on the
    /// SDK version and retry mode, and the browser edition sets the cap to 1
    /// because the JavaScript SDK retries there (web/bindings.cpp). A test
    /// subclass lowers it to exercise exhaustion quickly.
    unsigned max_retry_attempts_ = 11;

private:
    /// Send one request through the transport, retrying a retryable service
    /// error (a `__type` document whose exception name is transient, per
    /// is_transient_wire_error) with bounded exponential backoff + full jitter.
    /// Returns the final response body: a success body, a terminal
    /// error document, or the last retryable error document after the attempt
    /// cap (so parse_* maps the exact same error string the one-shot path
    /// would). An opaque transport-level failure (no `__type` to classify) is
    /// returned immediately. This is the single retry seam every
    /// non-waiter op routes through; the two waiters keep their own poll loop.
    Result<std::string> send_retrying(std::string_view operation, std::string_view body);

    /// The full-jitter backoff interval for the given 0-based attempt: a
    /// uniform draw in [0, min(cap, base * 2^attempt)], base 50ms, cap
    /// 1000ms. send_retrying reports it in the RetryEvent, then passes it to
    /// backoff_sleep, so the reported delay is the slept delay.
    std::chrono::milliseconds retry_delay(unsigned attempt);

    /// serialize -> send_retrying -> parse for an op whose response maps
    /// straight to its *Out (no composed error, no paging). Defined in
    /// wire_client.cpp; every instantiation is internal to that TU.
    template <class Out>
    Result<Out> round_trip(const WireRequest& req, Result<Out> (*parse)(const std::string&));

    Transport& transport_;
    // Borrowed (set_retry_observer). Atomic, as AwsDDBClient's slot is, so an
    // embedder may set or clear it from another thread while a request is
    // retrying; send_retrying loads it once per retry. The copy constructor
    // copies the current pointer, so WireClient stays copy-constructible as it
    // was before the slot became atomic (a bare std::atomic member would delete
    // the copy, a breaking change).
    struct ObserverSlot {
        std::atomic<RetryObserver*> ptr{nullptr};
        ObserverSlot() = default;
        ObserverSlot(const ObserverSlot& other) : ptr(other.ptr.load()) {}
    };
    ObserverSlot retry_observer_;
    std::string region_;
    std::string endpoint_;
    std::mt19937_64 rng_{std::random_device{}()};
};

}  // namespace ddbsh::wire

#endif  // DDBSH_WIRE_WIRE_CLIENT_HPP
