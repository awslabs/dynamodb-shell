// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// aws_ddb_client.hpp — the AWS-backed IDDBClient adapter (the ddbsh-aws
// component, alias ddbsh::aws).
//
// SDK BOUNDARY: this header REQUIRES the AWS SDK for C++ — it includes
// <aws/dynamodb/DynamoDBClient.h> and only compiles where the SDK's include
// paths are present. It is deliberately NOT one of the SDK-free engine headers:
// everything under include/ddbsh/*.hpp is SDK-free; everything under
// include/ddbsh/aws/*.hpp pulls the AWS SDK. An embedder who wants only the
// engine links ddbsh::ddbsh and never includes this; an embedder who wants the
// ready-made AWS client links ddbsh::aws and includes this.
//
// This is the SOLE place ddbsh::Value/request structs meet
// Aws::DynamoDB::Model::*. It owns the real DynamoDBClient and translates each
// engine request into an SDK request and each SDK response back into the
// library's SDK-free structs. It implements every IDDBClient operation: the
// data plane (items, queries, scans, vector search, transactions), the control
// plane (tables, TTL, backups, point-in-time recovery, limits, replica
// auto-scaling, table listing) and the ACTIVE/gone waiters, with full
// ddbsh::Value <-> Aws::AttributeValue translation. It also serves EXPLAIN via
// explain_request(), which serializes the SDK request each op would send
// (SerializePayload) without issuing it. It is the single, shared AWS
// translation used by BOTH the CLI and external embedders.

#ifndef DDBSH_AWS_AWS_DDB_CLIENT_HPP
#define DDBSH_AWS_AWS_DDB_CLIENT_HPP

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <aws/core/client/ClientConfiguration.h>
#include <aws/dynamodb/DynamoDBClient.h>

#include "ddbsh/iddbclient.hpp"

namespace ddbsh::aws {

namespace detail {
struct RetryObserverSlot;  // aws/retry_observer_strategy.hpp (internal)
}  // namespace detail

/// Concrete IDDBClient backed by the AWS SDK for C++.
class AwsDDBClient : public ddbsh::IDDBClient {
public:
    /// @param region    AWS region (empty => SDK default resolution).
    /// @param endpoint  endpoint override (empty => regional endpoint).
    AwsDDBClient(const std::string& region, const std::string& endpoint);

    /// Full-configuration ctor used by ddbsh::aws::open. The caller's
    /// `base_config` is the BASE the SDK client builds on (timeouts, retry
    /// strategy, max connections, proxy, …); ddbsh overlays region/endpoint
    /// (non-empty wins) and ALWAYS sets the ddbsh user-agent last, so the
    /// service still sees "ddbsh - version X.Y[.Z]" regardless of the caller's
    /// config. `waiter_timeout` caps how long the CREATE/DROP ACTIVE/gone
    /// waiters poll (a poll-loop budget, SDK-free in nature); nullopt sets no
    /// time limit, as the original's loop had none. `profile`
    /// (non-empty) resolves credentials from that named profile instead of the
    /// default chain.
    AwsDDBClient(const std::string& region, const std::string& endpoint,
                 const Aws::Client::ClientConfiguration& base_config,
                 std::optional<std::chrono::milliseconds> waiter_timeout = std::nullopt,
                 const std::string& profile = "");

    ~AwsDDBClient() override;

    /// Rebuild the underlying SDK client for a new region/endpoint, mirroring
    /// the original reconnect(). Credentials re-resolve through the named
    /// profile when one was given, else the SDK default chain (which honors
    /// AWS_PROFILE + role_arn/source_profile AssumeRole), so a cross-region
    /// CONNECT switches both the endpoint and the credentials, as the original
    /// did. Returns success; constructing the
    /// client performs no network I/O (no liveness probe: the original's
    /// post-reconnect ListTables is omitted, since it is not observable in the
    /// goldens).
    Result<void> connect(const std::string& region, const std::string& endpoint) override;

    Result<GetItemOut> get_item(const GetItemIn&) override;
    Result<QueryOut> query(const QueryIn&) override;
    Result<ScanOut> scan(const ScanIn&) override;
    Result<SearchVectorsOut> search_vectors(const SearchVectorsIn&) override;
    Result<PutItemOut> put_item(const PutItemIn&) override;
    Result<UpdateItemOut> update_item(const UpdateItemIn&) override;
    Result<DeleteItemOut> delete_item(const DeleteItemIn&) override;
    Result<TransactGetItemsOut> transact_get_items(const TransactGetItemsIn&) override;
    Result<TransactWriteItemsOut> transact_write_items(const TransactWriteItemsIn&) override;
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
    Result<TimeToLiveOut> describe_time_to_live(const DescribeTimeToLiveIn&) override;
    Result<ContinuousBackupsOut> describe_continuous_backups(
        const DescribeContinuousBackupsIn&) override;
    Result<TableReplicaAutoScalingOut> describe_table_replica_auto_scaling(
        const DescribeTableReplicaAutoScalingIn&) override;
    Result<void> wait_for_table_gone(const std::string& table_name) override;
    Result<void> wait_for_table_active(const std::string& table_name) override;
    Result<std::string> explain_request(const ExplainRequest&) override;

    /// SHOW CONNECTION descriptor: the AWS SDK binding.
    /// The transport is the AWS SDK for C++ calling DynamoDB directly (no wire
    /// proxy); the session reports the region/endpoint separately.
    std::string connection_descriptor() const override;

    /// Register the retry observer. rebuild() wraps the SDK
    /// client's RetryStrategy (the caller's base_config retryStrategy when set,
    /// else the SDK default) in a decorator that raises one RetryEvent per
    /// retry the SDK decides to make, before it sleeps. The registration lives
    /// in a slot this client owns, so it survives connect(). Borrowed pointer;
    /// nullptr clears.
    void set_retry_observer(ddbsh::RetryObserver* observer) override;

private:
    // Construct (or replace) the underlying SDK client for a region/endpoint.
    // Shared by the ctor and connect() so both resolve credentials/endpoint the
    // same way. Applies base_config_ (if any) as the base, overlays
    // region/endpoint/user-agent, and honors profile_ for credentials.
    void rebuild(const std::string& region, const std::string& endpoint);

    std::unique_ptr<Aws::DynamoDB::DynamoDBClient> client_;
    std::optional<Aws::Client::ClientConfiguration> base_config_;  // caller's base
    std::optional<std::chrono::milliseconds> waiter_timeout_;      // waiter poll budget
    std::string profile_;                                          // explicit credential profile
    // The retry-observer registration shared with every decorator rebuild()
    // installs. Held by shared_ptr so a strategy the SDK still holds
    // never points into a destroyed client. Opaque here: the decorator is the
    // component's internal aws/retry_observer_strategy.hpp.
    std::shared_ptr<detail::RetryObserverSlot> retry_slot_;
};

/// Read the `ca_bundle` setting from the resolved AWS config profile.
///
/// The AWS SDK for C++ (1.11.916, the version ddbsh links) does NOT populate
/// ClientConfiguration.caFile from a profile's `ca_bundle` key on its own — the
/// token appears nowhere in the SDK. ddbsh therefore reads it explicitly here,
/// via Aws::Config::GetCachedConfigProfile(profile).GetValue("ca_bundle") (the
/// config file, where `aws configure set ca_bundle --profile <p>` writes it, NOT
/// the credentials file). This is the lowest-precedence CA-bundle source: the
/// CLI passes the result to ddbsh::cli::resolve_ca_bundle beneath the
/// `--ca-bundle` flag and the `AWS_CA_BUNDLE` environment variable.
///
/// The profile honored is `explicit_profile` when non-empty, else the one the
/// SDK selects for credentials (Aws::Auth::GetConfigProfileName):
/// `AWS_DEFAULT_PROFILE`, else `AWS_PROFILE`, else `"default"`.
///
/// @param explicit_profile  an explicitly selected profile (e.g. an embedder's
///                          OpenOptions profile); nullopt/empty => env/default.
/// @return the profile's `ca_bundle` value (assigned to caFile verbatim, with no
///         `~` expansion), or nullopt when the key is absent/empty.
/// @note Requires Aws::InitAPI to have run (the SDK config cache). An isolated
///       test pointing AWS_CONFIG_FILE at a temp file must set it BEFORE InitAPI
///       or call Aws::Config::ReloadCachedConfigFile() after writing it.
std::optional<std::string> profile_ca_bundle(const std::optional<std::string>& explicit_profile);

}  // namespace ddbsh::aws

#endif  // DDBSH_AWS_AWS_DDB_CLIENT_HPP
