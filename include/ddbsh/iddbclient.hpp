// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// iddbclient.hpp — the injected DynamoDB client seam.
//
// A narrow, pure interface the engine drives. Request/response types are the
// library's OWN SDK-free POD structs (built from ddbsh::Value), so public
// headers never mention Aws::. The AWS-backed ddbsh::aws::AwsDDBClient
// translates to/from the AWS SDK for C++; ddbsh::wire::WireClient serializes
// to AWS JSON 1.0 over a Transport (the browser and Python editions); the
// in-memory ddbsh::testing::MemoryClient and the test FakeDDBClient fill these
// structs directly, so the whole engine is unit-testable with no AWS account.
//
// The interface covers every DynamoDB call the engine makes:
//   * data plane: GetItem, Query, Scan, SearchVectors, PutItem, UpdateItem,
//     DeleteItem, TransactGetItems, TransactWriteItems;
//   * tables: CreateTable, UpdateTable, DeleteTable, DescribeTable, ListTables
//     (the full list, or one page at a time), DescribeLimits, and the
//     ACTIVE / gone waiters that follow CREATE and DROP;
//   * table settings: UpdateTimeToLive, DescribeTimeToLive,
//     UpdateContinuousBackups, DescribeContinuousBackups (PITR),
//     DescribeTableReplicaAutoScaling;
//   * backups: CreateBackup, DeleteBackup, DescribeBackup, ListBackups,
//     RestoreTableFromBackup, RestoreTableToPointInTime.
// It also carries connect() (switch region/endpoint, no API call),
// explain_request() (serialize a request for EXPLAIN without sending it),
// connection_descriptor() (SHOW CONNECTION) and set_retry_observer() (retry
// notification, retry_event.hpp).

#ifndef DDBSH_IDDBCLIENT_HPP
#define DDBSH_IDDBCLIENT_HPP

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ddbsh/result.hpp"
#include "ddbsh/retry_event.hpp"
#include "ddbsh/table_schema.hpp"
#include "ddbsh/value.hpp"

namespace ddbsh {

/// A single returned row: attribute name -> Value (source order; Renderer
/// sorts). This is an engine SPI request/response type; the embedding API
/// exposes rows through the typed, null-aware ddbsh::Row / ddbsh::Cell surface
/// (ddbsh/connection.hpp). (The former ItemRow::get convenience was removed,
/// superseded by Row::get_string/get_int/... and Row::cell.)
struct ItemRow {
    ValueMap attributes;
};

/// ExpressionAttributeNames: token (`#a...`) -> real attribute name, in token
/// order (the engine builds these from the SymbolTable, which is ordered).
using ExpressionAttributeNames = std::vector<std::pair<std::string, std::string>>;

/// How much consumed-capacity detail a read/write asks the service to return.
/// Mirrors the SDK's ReturnConsumedCapacity; the Renderer maps it to the exact
/// "NONE"/"TOTAL"/"INDEXES" token in EXPLAIN output. Default NONE; a
/// ratelimit forces TOTAL at plan time.
enum class ReturnConsumedCapacity { none, total, indexes };

/// RETURN VALUES selector (public seam mirror of engine::ReturnValue). Threaded
/// into PutItem (REPLACE) and UpdateItem/DeleteItem; the returned-item DISPLAY
/// is rendered from the matching *Out::attributes (the ddbsh-rv-test goldens).
/// Default `none`. Declared here (before the request structs) so PutItemIn can
/// carry it.
enum class ReturnValue { none, all_old, all_new, updated_old, updated_new };

/// Consumed-capacity figures a read/write returns when ReturnConsumedCapacity
/// is not NONE. Each field is optional because the SDK sets them independently
/// (a TableName plus any of CapacityUnits / ReadCapacityUnits /
/// WriteCapacityUnits). The engine totalizes these across paginated Query/Scan
/// responses (the original's CConsumedCapacityTotalizer) and the Renderer
/// formats the `SELECT (table, cu, rcu, wcu)` line only when the user asked
/// for it (RETURN CONSUMED CAPACITY) — a ratelimit forces the service to return
/// capacity but does not display it.
struct ConsumedCapacity {
    std::optional<std::string> table_name;
    std::optional<double> capacity_units;
    std::optional<double> read_capacity_units;
    std::optional<double> write_capacity_units;
};

// ---- GetItem ---------------------------------------------------------------
// The engine aliases projection attributes through a SymbolTable, so the
// request carries the serialized ProjectionExpression and the matching
// ExpressionAttributeNames (not a raw column list) — this keeps the aliasing
// deterministic and shared with the Query/Scan paths for byte-identical
// EXPLAIN output. get_gud_key supplies the literal Key map (no
// aliases), matching the original.
struct GetItemIn {
    std::string table_name;
    ValueMap key;
    std::optional<std::string> projection_expression;
    ExpressionAttributeNames expression_attribute_names;
    bool consistent_read = false;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
};
struct GetItemOut {
    std::optional<ItemRow> item;
    std::optional<ConsumedCapacity> consumed_capacity;
};

// ---- Query -----------------------------------------------------------------
struct QueryIn {
    std::string table_name;
    std::optional<std::string> index_name;
    std::string key_condition_expression;
    std::optional<std::string> filter_expression;
    std::optional<std::string> projection_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
    bool consistent_read = false;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
    std::optional<ValueMap> exclusive_start_key;  // pagination cursor
};
struct QueryOut {
    std::vector<ItemRow> items;
    std::optional<ValueMap> last_evaluated_key;
    std::optional<ConsumedCapacity> consumed_capacity;
};

// ---- Scan ------------------------------------------------------------------
struct ScanIn {
    std::string table_name;
    std::optional<std::string> index_name;
    std::optional<std::string> filter_expression;
    std::optional<std::string> projection_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
    bool consistent_read = false;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
    std::optional<ValueMap> exclusive_start_key;
};
struct ScanOut {
    std::vector<ItemRow> items;
    std::optional<ValueMap> last_evaluated_key;
    std::optional<ConsumedCapacity> consumed_capacity;
};

// ---- PutItem ---------------------------------------------------------------
struct PutItemIn {
    std::string table_name;
    ValueMap item;
    std::optional<std::string> condition_expression;
    std::vector<std::pair<std::string, std::string>> expression_attribute_names;
    ValueMap expression_attribute_values;
    ReturnValue return_values = ReturnValue::none;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
};
/// REPLACE may request RETURN VALUES (ALL_OLD) and a ratelimit forces
/// ReturnConsumedCapacity=TOTAL, so the PutItem response can carry both
/// (mirrors UpdateItemOut/DeleteItemOut). INSERT forces ReturnValue::none
/// (grammar) so an INSERT's PutItemOut never carries attributes.
struct PutItemOut {
    std::optional<ItemRow> attributes;
    std::optional<ConsumedCapacity> consumed_capacity;
};

// ---- UpdateItem / DeleteItem ----------------------------------------------
// UPDATE/UPSERT and DELETE issue one UpdateItem/DeleteItem per addressed item
// (as the original did). The engine builds the UpdateExpression /
// ConditionExpression and aliases every attribute/value through a SymbolTable,
// so the request carries the serialized strings plus the matching
// ExpressionAttribute* maps (not raw column lists) — identical aliasing to the
// Query/Scan/Put paths for byte-exact EXPLAIN. `key` is the literal item key
// (get_gud_key on the single-write path, or an enumerated row's key on the
// bulk path). The RETURN VALUES selector (ddbsh::ReturnValue) is declared near
// the top of this header, before the request structs.

struct UpdateItemIn {
    std::string table_name;
    ValueMap key;
    std::string update_expression;  ///< "SET ..." | "REMOVE ..."
    std::optional<std::string> condition_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
    ReturnValue return_values = ReturnValue::none;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
};
struct UpdateItemOut {
    std::optional<ItemRow> attributes;  ///< RETURN VALUES payload
    std::optional<ConsumedCapacity> consumed_capacity;
};

struct DeleteItemIn {
    std::string table_name;
    ValueMap key;
    std::optional<std::string> condition_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
    ReturnValue return_values = ReturnValue::none;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
};
struct DeleteItemOut {
    std::optional<ItemRow> attributes;
    std::optional<ConsumedCapacity> consumed_capacity;
};

// ---- DeleteTable -----------------------------------------------------------
// DROP TABLE issues DeleteTable then (unless NOWAIT) waits for the table to be
// gone. The request carries only the table name; the SDK-free struct keeps
// the public seam AWS-type-free.
struct DeleteTableIn {
    std::string table_name;
};
struct DeleteTableOut {};

// ---- CreateTable -----------------------------------------------------------
// CREATE TABLE issues CreateTable then (unless NOWAIT) waits for the table to
// become ACTIVE. The request carries the full SDK-free table
// definition (ddbsh/table_schema.hpp) — the same value types the parse result
// builds — so the public seam stays AWS-type-free; the CLI-side adapter
// translates it to Aws::DynamoDB::Model::CreateTableRequest.
//
// `billing == nullopt` means "no billing clause": the service defaults to
// on-demand (PAY_PER_REQUEST), which the adapter applies — matching the
// original create_table.cpp, which set PAY_PER_REQUEST when no billing clause
// was given. A present `billing` with mode pay_per_request and an
// empty `od` is a bare `BILLING MODE ON DEMAND`; both `od` units == -1 is
// `THROUGHPUT UNLIMITED`.
struct CreateTableIn {
    std::string table_name;
    std::vector<AttributeDef> attribute_definitions;
    KeySchema key_schema;
    std::optional<BillingModeAndThroughput> billing;  ///< nullopt => default on-demand
    std::optional<WarmThroughput> warm;
    std::vector<Gsi> gsis;
    std::vector<Lsi> lsis;
    std::vector<VectorIndexDef> vector_indexes;  ///< CreateTable.VectorIndexes
    std::optional<StreamSpec> stream;
    std::optional<SseSpec> sse;
    TableClass table_class = TableClass::standard;
    bool deletion_protection = false;
    std::vector<Tag> tags;
};
struct CreateTableOut {};

// ---- UpdateTable -----------------------------------------------------------
// ALTER TABLE SET ... issues UpdateTable (the original
// CUpdateTableCommand). Unlike CreateTable, every field is OPTIONAL and set
// only when the clause provided it: the original built one UpdateTableRequest
// and set exactly the attributes the clause selected, leaving the rest unset so
// the SDK omits them from the payload. The request carries SDK-free value
// types (ddbsh/table_schema.hpp) shared with the parse result, keeping the
// public seam AWS-type-free; the CLI adapter translates it to
// Aws::DynamoDB::Model::UpdateTableRequest, setting only the present fields.
//
// Billing fidelity: a present `billing` always sets BOTH BillingMode
// and the matching throughput (provisioned => ProvisionedThroughput;
// on-demand => OnDemandThroughput with the -1 clear-one / UNLIMITED clear-both
// sentinels). `table_class` / `deletion_protection` are optional<> (NOT a
// defaulted value) so "clause absent" serializes to NO TableClass /
// DeletionProtectionEnabled in the request, matching the original's unset
// fields. `attribute_definitions` + `gsi_updates` carry the CREATE / UPDATE /
// DROP GSI actions. `replica` carries the ONE ReplicationGroupUpdate for an
// ALTER TABLE ... REPLICA; it is set ONLY for a replica ALTER (and then the
// other fields stay unset), nullopt for a plain SET — one UpdateTableIn backs
// both because both are UpdateTable calls.
struct UpdateTableIn {
    std::string table_name;
    std::optional<BillingModeAndThroughput> billing;  ///< SET billing_mode_and_throughput
    std::optional<WarmThroughput> warm;               ///< SET warm_throughput
    std::optional<SseSpec> sse;                       ///< SET sse_specification
    std::optional<StreamSpec> stream;                 ///< SET stream_specification
    std::optional<TableClass> table_class;            ///< SET table_class (nullopt => unset)
    std::optional<bool> deletion_protection;  ///< SET deletion protection (nullopt => unset)
    std::vector<AttributeDef> attribute_definitions;  ///< new key attrs for CREATE GSI
    std::vector<GsiUpdate> gsi_updates;               ///< CREATE / UPDATE / DROP GSI actions
    std::vector<VectorIndexUpdateDef>
        vector_index_updates;              ///< CREATE / DROP vector index (one per call)
    std::optional<ReplicaUpdate> replica;  ///< ADD / DROP / UPDATE REPLICA (nullopt for plain SET)
};
struct UpdateTableOut {};

// ---- UpdateTimeToLive ------------------------------------------------------
// ALTER TABLE SET TTL ( attr ) / SET TTL DISABLED issues UpdateTimeToLive after
// a DescribeTimeToLive probe (the original CUpdateTableTTLCommand).
// `enabled` sets TimeToLiveSpecification.Enabled; `attribute_name` is the TTL
// attribute — the user-supplied name on enable, or the existing name (read back
// from DescribeTimeToLive) on disable. The SDK-free struct keeps the seam
// AWS-type-free; the CLI adapter translates it to
// Aws::DynamoDB::Model::UpdateTimeToLiveRequest and composes the
// "Error updating TTL. ..." failure message the original logged, without the
// original's `[file, line]` log prefix.
struct UpdateTimeToLiveIn {
    std::string table_name;
    bool enabled = false;
    std::string attribute_name;
};
struct UpdateTimeToLiveOut {};

// ---- UpdateContinuousBackups (PITR) ----------------------------------------
// ALTER TABLE SET PITR ENABLED / SET PITR DISABLED issues UpdateContinuousBackups
// (the original CUpdatePITRCommand). `enabled` sets the
// PointInTimeRecoverySpecification.PointInTimeRecoveryEnabled flag. On success
// the executor emits the `ALTER` status token. The SDK-free struct keeps the
// seam AWS-type-free; the CLI adapter translates it to
// Aws::DynamoDB::Model::UpdateContinuousBackupsRequest and composes the
// byte-exact "Setting PITR failed. ..." failure message the original logged.
// EXPLAIN serializes it under the quirky label
// `UpdateContinuousBackupsRequest(...)` — one of the two EXPLAIN labels the
// original gives a `Request` suffix (the other is
// `RestoreTableToPointInTimeRequest(...)`).
struct UpdateContinuousBackupsIn {
    std::string table_name;
    bool enabled = false;
};
struct UpdateContinuousBackupsOut {};

// ---- Backup / Restore ------------------------------------------------------
// The backup/restore family (the original create_backup/drop_backup/
// describe_backup/restore_backup/restore_pitr commands). Each request struct is
// SDK-free; the CLI adapter translates to the matching
// Aws::DynamoDB::Model::*Request and back. The status-token verbs carry a
// token-only Out; DescribeBackup returns a report view.

// CREATE BACKUP: BACKUP TABLE <t> CALLED <name> -> CreateBackup.
struct CreateBackupIn {
    std::string table_name;
    std::string backup_name;
};
struct CreateBackupOut {};  // token-only ("BACKUP")

// DROP BACKUP <arn> -> DeleteBackup (the original drop_backup.cpp; EXPLAIN emits
// `DeleteBackup(...)`).
struct DeleteBackupIn {
    std::string backup_arn;
};
struct DeleteBackupOut {};  // token-only ("DROP BACKUP")

// One element of a backed-up table's key schema, for the DESCRIBE BACKUP report
// (the original iterated SourceTableDetails.GetKeySchema() generically, mapping
// KeyType -> name). `key_type` is the mapped name ("HASH"/"RANGE"); the adapter
// fills it so the engine needs no enum<->name table.
struct BackupKeySchemaElement {
    std::string key_type;
    std::string attribute_name;
};

// DESCRIBE BACKUP <arn> -> DescribeBackup. Out carries exactly the fields the
// report prints, in the original's order. The adapter pre-formats all
// datetimes to ISO-8601 so the engine stays SDK-free.
struct DescribeBackupIn {
    std::string backup_arn;
};
struct DescribeBackupOut {
    std::string source_table_name;
    std::string source_table_id;
    std::string source_table_arn;
    long long table_size_bytes = 0;
    long long item_count = 0;
    std::vector<BackupKeySchemaElement> key_schema;
    std::string table_creation_datetime;                         ///< ISO-8601 (adapter-formatted)
    std::optional<std::string> billing_mode;                     ///< set iff BillingModeHasBeenSet
    std::optional<std::pair<long long, long long>> provisioned;  ///< (RCU,WCU) iff set
    std::string backup_name;
    std::string backup_arn;
    long long backup_size_bytes = 0;
    std::string backup_status;
    std::string backup_type;
    std::string backup_creation_datetime;  ///< ISO-8601
    std::string backup_expiry_datetime;    ///< ISO-8601
};

// RESTORE TABLE <target> FROM BACKUP <arn> -> RestoreTableFromBackup. Note the
// slot order: `target` is the new table, `backup_arn` the source.
struct RestoreFromBackupIn {
    std::string target_table_name;
    std::string backup_arn;
};
struct RestoreFromBackupOut {};  // token-only ("RESTORE")

// RESTORE TABLE <target> FROM <source> TO PITR <ts> -> RestoreTableToPointInTime
// (`target` is the new table, `source` the existing source table). The
// adapter owns the ISO-8601 -> Aws::Utils::DateTime parse and surfaces a
// malformed timestamp as an Error. EXPLAIN emits the quirky
// `RestoreTableToPointInTimeRequest(...)` label.
struct RestoreToPitrIn {
    std::string source_table_name;
    std::string target_table_name;
    std::string restore_datetime;  ///< ISO-8601 (unquoted T_TIMESTAMP)
};
struct RestoreToPitrOut {};  // token-only ("RESTORE")

// ---- DescribeLimits (SHOW LIMITS) ------------------------------------------
// SHOW LIMITS issues DescribeLimits then a paginated ListTables + DescribeTable
// per table (the original show_limits.cpp). This struct carries only the
// account/table max figures; the per-table throughput sums are computed by the
// executor from describe_table.
struct DescribeLimitsIn {};
struct DescribeLimitsOut {
    long long account_max_rcu = 0;
    long long account_max_wcu = 0;
    long long table_max_rcu = 0;
    long long table_max_wcu = 0;
};

// ---- ListBackups (SHOW BACKUPS) --------------------------------------------
// SHOW [type] BACKUPS [<t>] pages ListBackups (limit 100) until the cursor is
// empty (the original show_backups.cpp). `table_name`/`backup_type` are set
// only when the user supplied them (the filter is passed through unvalidated,
// as the original did). The adapter pre-formats datetimes.
struct ListBackupsIn {
    std::optional<std::string> table_name;
    std::optional<std::string> backup_type;
    int limit = 100;
    std::optional<std::string> exclusive_start_backup_arn;  ///< pagination cursor
};
struct BackupSummaryRow {
    std::string table_name;
    std::string backup_name;
    std::string backup_status;
    std::string backup_arn;
    std::string creation_datetime;  ///< ISO-8601
    std::string expiry_datetime;    ///< ISO-8601
};
struct ListBackupsOut {
    std::vector<BackupSummaryRow> summaries;
    std::optional<std::string> last_evaluated_backup_arn;  ///< empty/absent => done
};

// ---- ListTables ------------------------------------------------------------
// The raw table-name list, used where the whole list is needed at once (SHOW
// LIMITS sums throughput over every table). Pagination is folded in by the
// client (it follows LastEvaluatedTableName), so callers get the full list.
// SHOW TABLES, which also describes each table, reads one page at a time
// through list_tables_page instead.
struct ListTablesIn {};
struct ListTablesOut {
    std::vector<std::string> table_names;
};

// ---- ListTables, one page (SHOW TABLES) -------------------------------------
// SHOW TABLES reads ListTables one page at a time so each row reaches the sink
// as soon as its describe calls return, as the original show_tables.cpp did.
// No Limit is sent; DynamoDB's default page is 100 names, the
// page size the original asked for.
struct ListTablesPageIn {
    /// The previous page's last_evaluated_table_name. nullopt, or an empty
    /// string (which DynamoDB never returns as a cursor), => the first page.
    std::optional<std::string> exclusive_start_table_name;
};
struct ListTablesPageOut {
    std::vector<std::string> table_names;
    std::optional<std::string> last_evaluated_table_name;  ///< nullopt => last page
};

// ---- DescribeTable ---------------------------------------------------------
// Two consumers share this one DescribeTable view:
//   * the planner, which needs only the key schema to decide GetItem/Query/Scan
//     (the original did this via DescribeTable in get_key_schema); LSIs are
//     searched before GSIs when resolving a `.index`; and
//   * the SHOW TABLES / DESCRIBE report, which needs the table's status,
//     billing/throughput, table class, identifiers and index counts.
// The report fields are populated by the adapter from the SDK TableDescription;
// the planner ignores them. Enum-valued fields are stored as the SDK mapper's
// NAME string (e.g. "ACTIVE", "PROVISIONED") so the engine needs no enum<->name
// tables and the FakeDDBClient can set them directly. `has`-style optionals
// mirror the SDK's *HasBeenSet() so the report reproduces the original's
// defaulting (e.g. the PAY_PER_REQUEST "*" / STANDARD "*" markers, show_tables
// .cpp). The fields only the full DESCRIBE report needs follow below; PITR and
// replica auto-scaling come from their own calls (describe_continuous_backups,
// describe_table_replica_auto_scaling).
struct TableKeySchema {
    std::vector<std::string> hash_keys;  ///< partition (HASH) key attrs, composite order
    std::vector<std::string>
        range_keys;  ///< sort (RANGE) key attrs, composite order (may be empty)
};

/// Warm-throughput description for the DESCRIBE report (table-level and
/// per-GSI). Set only when the SDK reported warm throughput. `status` is the
/// mapped status name ("ACTIVE"/"UPDATING"/...) — the table level maps it via
/// TableStatusMapper, a GSI via IndexStatusMapper, both yielding the same
/// strings (describe.cpp __show_table_warm_throughput / __show_gsi).
struct WarmThroughputDescription {
    long long read_units_per_second = 0;
    long long write_units_per_second = 0;
    std::string status;
};

struct SecondaryIndexSchema {
    std::string index_name;
    TableKeySchema key_schema;

    // ---- DESCRIBE report detail -------------------------------------------
    // The planner and SHOW TABLES set only index_name + key_schema; the DESCRIBE
    // adapter fills the rest for a GSI. LSIs leave the GSI-only fields default:
    // the original __show_lsi prints only name + key schema (describe.cpp).
    Projection projection{};  ///< GSI projection (type + non-key attrs)
    bool projection_set = false;
    std::string index_status{};  ///< mapped IndexStatus name ("ACTIVE"/...)
    bool backfilling = false;
    long long provisioned_read_capacity_units = 0;
    long long provisioned_write_capacity_units = 0;
    bool on_demand_throughput_set = false;
    long long on_demand_max_read_request_units = -1;
    long long on_demand_max_write_request_units = -1;
    std::optional<WarmThroughputDescription> warm_throughput{};
};

/// A vector index's schema as read back from DescribeTable (SDK
/// VectorIndexDescription). The planner classifies a named `.index`
/// as a vector index by finding it in DescribeTableOut::vector_indexes (vs the
/// GSI/LSI lists), and uses `dimensions` to pre-validate the search-vector
/// length. The DESCRIBE / SHOW CREATE TABLE renderers reconstruct the `vsi(…)`
/// clause from these fields. `index_status` is the mapped IndexStatus
/// name ("ACTIVE"/"CREATING"/...), set by the adapter.
struct VectorIndexSchema {
    std::string index_name;
    std::string vector_attr;
    long long dimensions = 0;
    VectorDistance distance = VectorDistance::cosine;
    std::vector<SearchSchemaElem> search_schema;
    Projection projection{};
    bool projection_set = false;
    std::string index_status{};
};
struct DescribeTableIn {
    std::string table_name;
};
struct DescribeTableOut {
    std::string table_name;
    TableKeySchema key_schema;
    std::vector<SecondaryIndexSchema> local_secondary_indexes;
    std::vector<SecondaryIndexSchema> global_secondary_indexes;
    std::vector<VectorIndexSchema> vector_indexes;  ///< vector indexes

    // ---- Report fields (SHOW TABLES; shared with DESCRIBE) ----------------
    std::string table_status;  ///< mapped TableStatus name ("ACTIVE", ...)
    std::string table_id;
    std::string table_arn;
    /// Mapped BillingMode name, set iff the SDK BillingModeSummary was present.
    std::optional<std::string> billing_mode_summary;
    /// Whether the SDK ProvisionedThroughput was present (used only when no
    /// BillingModeSummary — the original's fallback to "PROVISIONED").
    bool provisioned_throughput_set = false;
    /// Mapped TableClass name, set iff the SDK TableClassSummary was present
    /// (absent => the report shows "STANDARD*").
    std::optional<std::string> table_class_summary;

    // ---- Full DESCRIBE report fields (describe.cpp) -----------------------
    // Populated by the adapter for DESCRIBE; SHOW TABLES and the planner ignore
    // them. These carry the detail the one-line SHOW TABLES row does not need:
    // attribute definitions, timestamps/sizes, throughput numbers, warm
    // throughput, stream and SSE state (per-index detail lives on the
    // SecondaryIndexSchema entries above).
    std::vector<AttributeDef> attribute_definitions;
    std::string creation_date_time;  ///< ISO 8601 (formatted by the adapter)
    long long table_size_bytes = 0;
    long long item_count = 0;
    bool deletion_protection_enabled = false;
    /// Provisioned throughput numbers (used when billing is PROVISIONED — the
    /// SHOW TABLES fields above carry only the mode name, DESCRIBE needs these).
    long long provisioned_read_capacity_units = 0;
    long long provisioned_write_capacity_units = 0;
    /// On-demand max request units, set iff the SDK OnDemandThroughput was
    /// present (each unset dimension reports -1, as the original did).
    bool on_demand_throughput_set = false;
    long long on_demand_max_read_request_units = -1;
    long long on_demand_max_write_request_units = -1;
    std::optional<WarmThroughputDescription> warm_throughput;
    /// Stream: nullopt => "Stream: Disabled" (spec absent or disabled); a value
    /// => the mapped StreamViewType name (stream enabled), describe.cpp
    /// __show_stream.
    std::optional<std::string> stream_view_type;
    /// Whether the SDK StreamSpecification was present (mirrors
    /// StreamSpecificationHasBeenSet). SHOW CREATE TABLE needs it to tell "no
    /// STREAM clause" (absent) from "STREAM DISABLED" (present but not enabled);
    /// the DESCRIBE report ignores it (it keys only on stream_view_type).
    bool stream_specification_set = false;
    /// SSE: nullopt => "SSE: Not set"; a value => the mapped SSEStatus name
    /// ("ENABLED"/...), describe.cpp __show_table_sse.
    std::optional<std::string> sse_status;
};

// ---- DescribeTimeToLive ----------------------------------------------------
// SHOW TABLES and DESCRIBE pair DescribeTable with DescribeTimeToLive (the
// original CDescribeHelper issues both; a non-brief SHOW TABLES row needs BOTH
// to succeed, else it prints just the table name — show_tables.cpp). `status`
// is the mapped TimeToLiveStatus name ("ENABLED"/"ENABLING"/"DISABLING"/
// "DISABLED"); `attribute_name` is the TTL attribute, shown only when the
// status is ENABLED or ENABLING.
struct DescribeTimeToLiveIn {
    std::string table_name;
};
struct TimeToLiveOut {
    std::string status;
    std::string attribute_name;
};

// ---- DescribeContinuousBackups (PITR; DESCRIBE) ----------------------------
// DESCRIBE calls DescribeContinuousBackups to report PITR state
// (describe.cpp). The original prints a line only when the status is ENABLED or
// DISABLED, and silently skips the section when the call fails — so the DESCRIBE
// executor tolerates an Error here (it skips the section rather than failing).
struct DescribeContinuousBackupsIn {
    std::string table_name;
};
struct ContinuousBackupsOut {
    /// Mapped PointInTimeRecoveryStatus name ("ENABLED"/"DISABLED"); any other
    /// value => no PITR line (the original printed only on ENABLED/DISABLED).
    std::string pitr_status;
    std::string earliest_restorable_date_time;  ///< ISO 8601, set when ENABLED
    std::string latest_restorable_date_time;    ///< ISO 8601, set when ENABLED
};

// ---- DescribeTableReplicaAutoScaling (DESCRIBE) ----------------------------
// DESCRIBE calls DescribeTableReplicaAutoScaling and prints one line per replica
// region (describe.cpp __show_autoscaling). As with PITR, the original
// silently skips the section when the call fails, so the executor tolerates an
// Error here.
struct ReplicaAutoScalingDescription {
    std::string region_name;
    std::string replica_status;  ///< mapped ReplicaStatus name
};
struct DescribeTableReplicaAutoScalingIn {
    std::string table_name;
};
struct TableReplicaAutoScalingOut {
    std::vector<ReplicaAutoScalingDescription> replicas;
};

// ---- TransactGetItems ------------------------------------------------------
// A read transaction (BEGIN; <SELECTs>; COMMIT) issues ONE TransactGetItems
// with one Get per inner SELECT, each reduced to a full-key GetItem
// (transact-read.hpp). The engine aliases the projection through a SymbolTable
// (one per inner item, in parse order), so a Get carries the
// serialized ProjectionExpression + ExpressionAttributeNames; `key` is the
// literal get_gud_key map. A read transaction never carries values.
struct TransactGet {
    std::string table_name;
    ValueMap key;
    std::optional<std::string> projection_expression;
    ExpressionAttributeNames expression_attribute_names;
};
struct TransactGetItemsIn {
    std::vector<TransactGet> items;
};
struct TransactGetItemsOut {
    /// One response per Get, in request order. A missing item is nullopt; the
    /// original rendered every response (including empties) via show_item,
    /// which yields the empty string for an empty item (select_helper.cpp) —
    /// the engine maps nullopt/empty to an empty ItemRow, which the Renderer
    /// prints as a blank line (see TransactReadOutcome). The itxt goldens all
    /// hit existing keys; the empty-response shape is reproduced from the
    /// original and pinned by a unit test (transact_exec_test.cpp).
    std::vector<std::optional<ItemRow>> responses;
};

// ---- TransactWriteItems ----------------------------------------------------
// A write transaction (BEGIN; <writes>; COMMIT) issues ONE TransactWriteItems
// with one sub-item per inner write (transact-write.hpp). INSERT/
// REPLACE -> Put (one per row); UPDATE/UPSERT -> Update (full key); DELETE ->
// Delete (full key); EXISTS/NOT EXISTS SELECT -> ConditionCheck. No sub-item
// carries ReturnValues (the original never sets them in a transaction). Each
// sub-item's expression attributes come from a per-item SymbolTable.
struct TransactPut {
    std::string table_name;
    ValueMap item;
    std::optional<std::string> condition_expression;  ///< INSERT: attribute_not_exists(pk)
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
};
struct TransactUpdate {
    std::string table_name;
    ValueMap key;
    std::string update_expression;
    std::optional<std::string> condition_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
};
struct TransactDelete {
    std::string table_name;
    ValueMap key;
    std::optional<std::string> condition_expression;
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
};
struct TransactConditionCheck {
    std::string table_name;
    ValueMap key;
    std::string condition_expression;  ///< always present: attribute_[not_]exists(...)
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
};
using TransactWriteItem =
    std::variant<TransactPut, TransactUpdate, TransactDelete, TransactConditionCheck>;
struct TransactWriteItemsIn {
    std::vector<TransactWriteItem> items;
};
struct TransactWriteItemsOut {};

// ---- SearchVectors ---------------------------------------------------------
// SELECT … FROM table.vectorindex NEAREST <n> TO [ … ] plans to SearchVectors
// (never GetItem/Query/Scan). Field names pinned against AWS SDK for C++
// 1.11.916 headers: the filter member is SearchConditionExpression (NOT
// "FilterExpression"), the result list is SearchResults (NOT "Items"), and the
// query vector is a list of AttributeValues (a list of N Values here). The
// engine aliases the WHERE filter / projection through ONE SymbolTable, exactly
// as Query/Scan, for byte-deterministic EXPLAIN.

/// Vector-search consumed capacity (SDK VectorCapacity): request/write bytes.
/// Set only when the service returned a VectorCapacity on the ConsumedCapacity.
struct VectorConsumedCapacity {
    std::optional<double> vector_search_request_bytes;
    std::optional<double> vector_write_request_bytes;
};

struct SearchVectorsIn {
    std::string table_name;
    std::string index_name;
    ValueList search_vector;  ///< the query vector: a list of N Values -> SearchVector
    int topk = 0;             ///< -> TopK
    std::optional<std::string> search_condition_expression;  ///< WHERE -> SearchConditionExpression
    std::optional<std::string> projection_expression;  ///< SELECT list -> ProjectionExpression
    ExpressionAttributeNames expression_attribute_names;
    ValueMap expression_attribute_values;
    ReturnConsumedCapacity return_consumed_capacity = ReturnConsumedCapacity::none;
};
struct SearchVectorsOut {
    /// One SearchResultItem: its projected attributes plus a similarity Score.
    struct Row {
        ItemRow item;
        double score = 0.0;
    };
    std::vector<Row> results;  ///< service order == similarity order (SearchResults)
    std::optional<VectorConsumedCapacity> vector_capacity;  ///< SearchVectors ConsumedCapacity
};

/// A request to serialize for EXPLAIN WITHOUT executing. The AWS adapter
/// translates the active alternative to its SDK request and returns the raw
/// SerializePayload() string (WireClient returns its byte-identical
/// serialization); the engine never sees an Aws:: type. One alternative per API
/// the EXPLAIN paths can emit.
using ExplainRequest =
    std::variant<GetItemIn, QueryIn, ScanIn, PutItemIn, CreateTableIn, UpdateTableIn,
                 UpdateTimeToLiveIn, UpdateContinuousBackupsIn, DeleteTableIn, DescribeTableIn,
                 DescribeTimeToLiveIn, DescribeContinuousBackupsIn,
                 DescribeTableReplicaAutoScalingIn, UpdateItemIn, DeleteItemIn, TransactGetItemsIn,
                 TransactWriteItemsIn, CreateBackupIn, DeleteBackupIn, DescribeBackupIn,
                 RestoreFromBackupIn, RestoreToPitrIn, SearchVectorsIn>;

/// The DynamoDB client seam. Borrowed by Session (not owned); the embedder
/// guarantees the client outlives the Session.
class IDDBClient {
public:
    virtual ~IDDBClient() = default;

    /// Reconfigure which region/endpoint subsequent calls target, mirroring the
    /// original CONNECT (setRegionAndEndpoint, then CDDBSh::reconnect() before
    /// the next statement): the original rebuilt
    /// its DynamoDBClient and re-resolved credentials so every statement after a
    /// CONNECT hit the new region/endpoint. This is NOT a DynamoDB API call — it
    /// swaps the underlying client. The engine's CONNECT arm calls this so a
    /// CONNECT takes effect for every later statement in the same batch and
    /// across batches.
    ///
    /// The default is a no-op returning success: a client that is region-fixed
    /// (the test doubles, which never truly switch regions) inherits it
    /// unchanged, so adding this seam does not force every implementation to
    /// rebuild. The CLI's AwsDDBClient overrides it to actually rebuild the SDK
    /// client with the new region/endpoint. The original's reconnect() was
    /// non-fatal (it logged and continued); to match, the engine does not
    /// surface a connect() failure as the statement's Error.
    /// @param region    the new AWS region (empty => SDK default resolution).
    /// @param endpoint  the new endpoint override (empty => regional endpoint).
    virtual Result<void> connect(const std::string& region, const std::string& endpoint) {
        (void)region;
        (void)endpoint;
        return {};
    }

    virtual Result<GetItemOut> get_item(const GetItemIn&) = 0;
    virtual Result<QueryOut> query(const QueryIn&) = 0;
    virtual Result<ScanOut> scan(const ScanIn&) = 0;

    /// SearchVectors for a SELECT … FROM table.vectorindex NEAREST <n> TO [ … ].
    /// Reads a vector index via approximate-nearest-neighbor search (never
    /// GetItem/Query/Scan). Returns the TopK most similar items, each with a
    /// similarity Score. The default returns a service_error ("SearchVectors is
    /// not supported by this client") so a client/double without vector
    /// support need not override it; AwsDDBClient overrides it against the SDK
    /// SearchVectors API and WireClient over its Transport.
    virtual Result<SearchVectorsOut> search_vectors(const SearchVectorsIn&) {
        return fail(Errc::service_error, "SearchVectors is not supported by this client");
    }

    virtual Result<PutItemOut> put_item(const PutItemIn&) = 0;
    virtual Result<CreateTableOut> create_table(const CreateTableIn&) = 0;

    /// UpdateTable for an ALTER TABLE SET ... (the original
    /// CUpdateTableCommand). Sets only the fields the request carries; on
    /// success the executor emits the `ALTER` status token. A service failure
    /// is returned as an Error (the adapter composes the byte-exact
    /// "Update Table failed. ..." message the original logged).
    virtual Result<UpdateTableOut> update_table(const UpdateTableIn&) = 0;

    /// UpdateTimeToLive for an ALTER TABLE SET TTL ... (the original
    /// CUpdateTableTTLCommand). The executor probes DescribeTimeToLive first,
    /// then calls this (skipping it when disabling an already-disabled table).
    /// A service failure is returned as an Error (the adapter composes the
    /// "Error updating TTL. ..." message, without the original's `[file, line]`
    /// log prefix).
    virtual Result<UpdateTimeToLiveOut> update_time_to_live(const UpdateTimeToLiveIn&) = 0;

    /// UpdateContinuousBackups for an ALTER TABLE SET PITR ... (the original
    /// CUpdatePITRCommand). On success the executor emits the `ALTER`
    /// status token. A service failure is returned as an Error (the adapter
    /// composes the byte-exact "Setting PITR failed. ..." message).
    virtual Result<UpdateContinuousBackupsOut> update_continuous_backups(
        const UpdateContinuousBackupsIn&) = 0;

    /// CreateBackup for a BACKUP TABLE <t> CALLED <name> (the original
    /// create_backup.cpp). On success the executor emits the `BACKUP` token.
    virtual Result<CreateBackupOut> create_backup(const CreateBackupIn&) = 0;

    /// DeleteBackup for a DROP BACKUP <arn> (the original drop_backup.cpp). On
    /// success the executor emits the `DROP BACKUP` token.
    virtual Result<DeleteBackupOut> delete_backup(const DeleteBackupIn&) = 0;

    /// DescribeBackup for a DESCRIBE BACKUP <arn> (the original
    /// describe_backup.cpp). Returns the report view; datetimes are
    /// pre-formatted to ISO-8601 by the adapter.
    virtual Result<DescribeBackupOut> describe_backup(const DescribeBackupIn&) = 0;

    /// RestoreTableFromBackup for RESTORE TABLE <target> FROM BACKUP <arn>
    /// (restore_backup.cpp). On success the executor emits the `RESTORE` token.
    virtual Result<RestoreFromBackupOut> restore_table_from_backup(const RestoreFromBackupIn&) = 0;

    /// RestoreTableToPointInTime for RESTORE TABLE <target> FROM <source> TO PITR
    /// <ts> (restore_pitr.cpp). The adapter parses the ISO-8601 restore
    /// timestamp; a malformed timestamp is returned as an Error. On
    /// success the executor emits the `RESTORE` token.
    virtual Result<RestoreToPitrOut> restore_table_to_point_in_time(const RestoreToPitrIn&) = 0;

    /// DescribeLimits for SHOW LIMITS (show_limits.cpp). Returns the
    /// account/table max RCU/WCU; the executor also pages ListTables +
    /// describe_table to sum per-table throughput.
    virtual Result<DescribeLimitsOut> describe_limits(const DescribeLimitsIn&) = 0;

    /// ListBackups for SHOW [type] BACKUPS [<t>] (show_backups.cpp).
    /// One page per call; the executor loops on last_evaluated_backup_arn.
    virtual Result<ListBackupsOut> list_backups(const ListBackupsIn&) = 0;

    virtual Result<DeleteTableOut> delete_table(const DeleteTableIn&) = 0;
    virtual Result<ListTablesOut> list_tables(const ListTablesIn&) = 0;

    /// One page of ListTables (SHOW TABLES). The executor loops
    /// on `last_evaluated_table_name` and emits each page's rows before it
    /// requests the next page. The default returns the whole list_tables()
    /// result as a single last page, so a client that predates paging keeps
    /// working (its SHOW TABLES output is still correct, only less timely).
    /// AwsDDBClient and WireClient override it with one request per call.
    virtual Result<ListTablesPageOut> list_tables_page(const ListTablesPageIn& in) {
        if (in.exclusive_start_table_name.has_value() && !in.exclusive_start_table_name->empty()) {
            // The default never returns a cursor, so a caller passing one is
            // continuing a listing this client did not page: nothing remains.
            // An empty cursor means the first page (see ListTablesPageIn).
            return ListTablesPageOut{};
        }
        auto all = list_tables(ListTablesIn{});
        if (!all.has_value()) {
            return fail(all.error());
        }
        return ListTablesPageOut{std::move(all->table_names), std::nullopt};
    }

    virtual Result<DescribeTableOut> describe_table(const DescribeTableIn&) = 0;

    /// UpdateItem for a single addressed item (UPDATE/UPSERT). A
    /// ConditionalCheckFailedException is mapped by the adapter to
    /// `Error{Errc::conditional_check_failed, "The conditional request failed"}`
    /// so the UPDATE executor can intercept it and count it as a ccf
    /// rather than aborting; any other service error maps to Errc::service_error.
    virtual Result<UpdateItemOut> update_item(const UpdateItemIn&) = 0;

    /// DeleteItem for a single addressed item (DELETE). Same ccf
    /// mapping as update_item.
    virtual Result<DeleteItemOut> delete_item(const DeleteItemIn&) = 0;

    /// TransactGetItems for a read transaction (transact-read.hpp). A
    /// service failure (e.g. TransactionCanceledException) is mapped by the
    /// adapter to an Error whose message is the byte-exact
    /// "Transaction failed. <ExceptionName>. <RequestId>. <Message>" string the
    /// original logged; the transaction executor emits `ABORT` then returns
    /// that Error (exit nonzero).
    virtual Result<TransactGetItemsOut> transact_get_items(const TransactGetItemsIn&) = 0;

    /// TransactWriteItems for a write transaction (transact-write.hpp). Same
    /// failure mapping as transact_get_items: a cancellation yields the
    /// composed "Transaction failed. ..." Error. Success commits (the executor
    /// emits the `COMMIT` token).
    virtual Result<TransactWriteItemsOut> transact_write_items(const TransactWriteItemsIn&) = 0;

    /// DescribeTimeToLive for a table. SHOW TABLES / DESCRIBE pair
    /// it with describe_table; a failure here makes a non-brief SHOW TABLES row
    /// collapse to just the table name (the original's has_ttl() == false path).
    virtual Result<TimeToLiveOut> describe_time_to_live(const DescribeTimeToLiveIn&) = 0;

    /// DescribeContinuousBackups for a table (PITR state). Used only by
    /// DESCRIBE. The DESCRIBE executor skips the PITR line when this fails, so a
    /// returned Error is non-fatal to the command (matching the original's
    /// IsSuccess() guard).
    virtual Result<ContinuousBackupsOut> describe_continuous_backups(
        const DescribeContinuousBackupsIn&) = 0;

    /// DescribeTableReplicaAutoScaling for a table. Used only by
    /// DESCRIBE. As with PITR, the DESCRIBE executor skips the replica section
    /// when this fails, so a returned Error is non-fatal to the command.
    virtual Result<TableReplicaAutoScalingOut> describe_table_replica_auto_scaling(
        const DescribeTableReplicaAutoScalingIn&) = 0;

    /// Block (bounded exponential backoff, 100ms doubling to a 2s cap) until
    /// `table_name` reaches ACTIVE. Used by CREATE TABLE unless
    /// NOWAIT. Returns success when the table is ACTIVE, or an Error on a
    /// terminal control-plane failure (a non-retryable error, or a state that
    /// cannot progress to ACTIVE). The waiter lives behind the seam because it
    /// owns the SDK's error-classification/polling semantics; the
    /// FakeDDBClient returns immediately.
    virtual Result<void> wait_for_table_active(const std::string& table_name) = 0;

    /// Block (bounded exponential backoff, 100ms doubling to a 2s cap) until
    /// `table_name` no longer exists. Used by DROP TABLE unless
    /// NOWAIT. Returns success when the table is gone, or an Error on a
    /// terminal control-plane failure. The waiter lives behind the seam
    /// because it owns the SDK's error-classification/polling semantics; the
    /// FakeDDBClient returns immediately.
    virtual Result<void> wait_for_table_gone(const std::string& table_name) = 0;

    /// Serialize a planned request to its EXPLAIN body — the SDK's
    /// SerializePayload() output (tab-indented JSON) — WITHOUT executing it.
    /// Used only by the EXPLAIN paths; the serialization itself makes no service
    /// call (note EXPLAIN SELECT/INSERT still resolve the key schema via
    /// describe_table BEFORE building the request). The Renderer applies the
    /// explain_string/strip_newlines transform, so this returns the raw body.
    /// This is the sole EXPLAIN seam; the engine's
    /// executors wrap the body in `ApiName(...)` and pick the format.
    virtual Result<std::string> explain_request(const ExplainRequest&) = 0;

    /// A short, SDK-free, human-readable description of what this client talks
    /// to: the transport kind and, where known, its backend binding. Reported
    /// by SHOW CONNECTION so the engine can describe the
    /// running composition without knowing which concrete client is wired.
    /// Additive and purely informational — contacts no service. The default
    /// describes a direct client (no transport indirection); WireClient
    /// overrides it to report its Transport's descriptor, and the CLI's
    /// AwsDDBClient overrides it to report the AWS SDK binding.
    virtual std::string connection_descriptor() const { return "direct client"; }

    /// Register the observer the transport notifies before each retry it makes
    /// (see retry_event.hpp). The pointer is borrowed: the
    /// caller keeps the observer alive until it clears it or destroys the
    /// client. `nullptr` clears it. A registration survives connect(). The
    /// default ignores the observer, for a client with no retry loop of its
    /// own (the test doubles, MemoryClient); AwsDDBClient and WireClient
    /// override it.
    virtual void set_retry_observer(RetryObserver* observer) { (void)observer; }
};

}  // namespace ddbsh

#endif  // DDBSH_IDDBCLIENT_HPP
