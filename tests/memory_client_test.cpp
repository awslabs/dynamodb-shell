// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// memory_client_test.cpp — offline unit tests for MemoryClient's
// FilterExpression evaluation, opt-in bounded paging, transactions, the
// minimal control-plane state round-trip, its key encoding, and how it
// compares numbers and binaries.
//
// These exercise the new surfaces the way an embedder would — through a
// ddbsh::Connection driven against a genuine ddbsh::testing::MemoryClient (no
// AWS, no credentials, no network). The engine builds the serialized filter /
// key-condition / projection and the alias maps; MemoryClient interprets them.
// This offline coverage is ADDITIONAL to the real-DDB gate, never a
// substitute.

#include "ddbsh/connection.hpp"

#include <optional>
#include <string>
#include <utility>

#include <gtest/gtest.h>

#include "ddbsh/testing/memory_client.hpp"

namespace {

using ddbsh::Connection;
using ddbsh::ResultKind;
using ddbsh::SessionConfig;
using ddbsh::testing::MemoryClient;

// A hash-only table `t ( id )` seeded with rows carrying an `n` number and a
// `tag` string, for filter coverage.
void seed_filter_table(Connection& db) {
    ASSERT_TRUE(db.exec("create table t ( id string ) primary key ( id hash );").has_value());
    ASSERT_TRUE(
        db.exec("insert into t ( id, n, tag ) values ( \"a\", 1, \"alpha\" );").has_value());
    ASSERT_TRUE(db.exec("insert into t ( id, n, tag ) values ( \"b\", 5, \"beta\" );").has_value());
    ASSERT_TRUE(
        db.exec("insert into t ( id, n, tag ) values ( \"c\", 9, \"gamma\" );").has_value());
}

// ---- FilterExpression evaluation (scan + query) ----------------------------

TEST(MemoryClientFilter, ScanNumericComparison) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where n > 4;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);  // b (5), c (9)
    for (const ddbsh::Row& r : *rows) {
        EXPECT_GT(r.get_int("n").value_or(0), 4);
    }
}

TEST(MemoryClientFilter, ScanBetween) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where n between 2 and 8;");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);  // only b (5)
    EXPECT_EQ((*rows)[0].get_string("id"), "b");
}

TEST(MemoryClientFilter, ScanBeginsWith) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where begins_with(tag, \"be\");");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ((*rows)[0].get_string("id"), "b");
}

TEST(MemoryClientFilter, ScanContains) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where contains(tag, \"amm\");");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ((*rows)[0].get_string("id"), "c");  // "gamma"
}

// Issue #20: CONTAINS with a NULL, boolean or number
// operand, and the DynamoDB rule that an operand whose type cannot be in the
// path matches nothing (the live icont-* goldens pin the same results).
TEST(MemoryClientFilter, ScanContainsScalarOperands) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table c ( pk number ) primary key ( pk hash );").has_value());
    ASSERT_TRUE(db.exec("insert into c ( pk, l, s ) values ( 1, [1, NULL, \"x\"], \"hello\" );")
                    .has_value());
    ASSERT_TRUE(
        db.exec("insert into c ( pk, l, s ) values ( 3, [TRUE, 2], \"true\" );").has_value());
    ddbsh::PutItemIn put;
    put.table_name = "c";
    put.item = {{"pk", ddbsh::Value::number_value("4")},
                {"ns", ddbsh::Value::number_set({"5", "6"})},
                {"s", ddbsh::Value::string_value("five")}};
    ASSERT_TRUE(client.put_item(put).has_value());

    auto pks = [&](const std::string& where) {
        auto rows = db.query("select pk from c where " + where + ";");
        EXPECT_TRUE(rows.has_value()) << where;
        std::string out;
        if (rows.has_value()) {
            for (const auto& row : *rows) {
                out += std::to_string(row.get_int("pk").value_or(-1)) + " ";
            }
        }
        return out;
    };
    EXPECT_EQ(pks("contains(l, NULL)"), "1 ");
    EXPECT_EQ(pks("contains(l, TRUE)"), "3 ");
    EXPECT_EQ(pks("contains(l, 2)"), "3 ");
    EXPECT_EQ(pks("contains(l, 2.0)"), "3 ");  // numeric, not textual, equality
    EXPECT_EQ(pks("contains(ns, 5)"), "4 ");
    EXPECT_EQ(pks("contains(s, \"ell\")"), "1 ");
    // Type mismatch: false, not an error.
    EXPECT_EQ(pks("contains(s, NULL)"), "");
    EXPECT_EQ(pks("contains(s, 5)"), "");
    EXPECT_EQ(pks("contains(ns, \"5\")"), "");
}

TEST(MemoryClientFilter, ScanIn) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where n in ( 1, 9 );");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);  // a (1), c (9)
}

TEST(MemoryClientFilter, ScanAttributeExists) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);
    ASSERT_TRUE(db.exec("insert into t ( id, extra ) values ( \"d\", 1 );").has_value());

    auto rows = db.query("select * from t where attribute_exists(extra);");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ((*rows)[0].get_string("id"), "d");
}

TEST(MemoryClientFilter, ScanAttributeNotExists) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);
    ASSERT_TRUE(db.exec("insert into t ( id, extra ) values ( \"d\", 1 );").has_value());

    auto rows = db.query("select * from t where attribute_not_exists(extra);");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 3u);  // a, b, c lack `extra`
}

TEST(MemoryClientFilter, ScanAttributeType) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where attribute_type(n, number);");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 3u);  // every row's n is a number

    auto none = db.query("select * from t where attribute_type(n, string);");
    ASSERT_TRUE(none.has_value());
    EXPECT_EQ(none->size(), 0u);
}

TEST(MemoryClientFilter, ScanOr) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    auto rows = db.query("select * from t where n = 1 or n = 9;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);
}

TEST(MemoryClientFilter, ScanSizeOfString) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    // "alpha"/"gamma" are 5 chars, "beta" is 4.
    auto rows = db.query("select * from t where size(tag) = 4;");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ((*rows)[0].get_string("id"), "b");
}

TEST(MemoryClientFilter, QueryHashPlusFilter) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table m ( id string, yr number ) "
                        "primary key ( id hash, yr range );")
                    .has_value());
    ASSERT_TRUE(db.exec("insert into m ( id, yr, r ) values ( \"m1\", 2000, 3 );").has_value());
    ASSERT_TRUE(db.exec("insert into m ( id, yr, r ) values ( \"m1\", 2010, 7 );").has_value());

    // Hash equality (key condition) + a non-key predicate (filter).
    auto rows = db.query("select * from m where id = \"m1\" and r > 5;");
    ASSERT_TRUE(rows.has_value());
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ((*rows)[0].get_int("yr"), 2010);
}

// ---- Bounded paging (opt-in) -----------------------------------------------

TEST(MemoryClientPaging, PagedScanMatchesUnpagedBytes) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_filter_table(db);

    // Unpaged: the whole table in one page.
    auto full = db.exec("select * from t;");
    ASSERT_TRUE(full.has_value());
    std::string unpaged = full->render_all();

    // Paged one item at a time: the engine's executor follows the
    // LastEvaluatedKey cursor and aggregates every page. Output (under the CLI
    // sort the goldens use) is the same set of rows.
    client.set_page_size(1);
    auto paged = db.exec("select * from t;");
    ASSERT_TRUE(paged.has_value());
    EXPECT_EQ(paged->render_all(), unpaged);
    // Three rows total regardless of page size.
    auto rows = db.query("select * from t;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 3u);
}

TEST(MemoryClientPaging, PagedQueryCrossesBoundaries) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table m ( id string, yr number ) "
                        "primary key ( id hash, yr range );")
                    .has_value());
    for (int i = 0; i < 5; ++i) {
        std::string stmt =
            "insert into m ( id, yr ) values ( \"m1\", " + std::to_string(2000 + i) + " );";
        ASSERT_TRUE(db.exec(stmt).has_value());
    }

    client.set_page_size(2);  // forces 3 pages (2 + 2 + 1)
    auto rows = db.query("select * from m where id = \"m1\";");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 5u);
}

// ---- Not-equal ----------------------------------------------------------------

// The `ine-*` golden seed's base table: pk 1 with sk 1..9 (x = 10 * sk, except
// sk 4, which has no x), and pk 2 with sk 3 (x = 30).
void seed_ne_table(Connection& db) {
    ASSERT_TRUE(
        db.exec("create table ne ( pk number, sk number ) primary key ( pk hash, sk range );")
            .has_value());
    for (int sk = 1; sk <= 9; ++sk) {
        const std::string n = std::to_string(sk);
        const std::string stmt = sk == 4 ? "insert into ne ( pk, sk ) values ( 1, 4 );"
                                         : "insert into ne ( pk, sk, x ) values ( 1, " + n + ", " +
                                               std::to_string(10 * sk) + " );";
        ASSERT_TRUE(db.exec(stmt).has_value());
    }
    ASSERT_TRUE(db.exec("insert into ne ( pk, sk, x ) values ( 2, 3, 30 );").has_value());
}

std::string sks(const ddbsh::RowSet& rows) {
    std::string out;
    for (const ddbsh::Row& r : rows) {
        out += std::to_string(r.get_int("sk").value_or(-1)) + " ";
    }
    return out;
}

TEST(MemoryClientNotEqual, SortKeySplitReturnsTheRowsRealDynamoDbReturns) {
    // The rows ine-ne-rows / ine-bang-rows pin on real DynamoDB, in order.
    for (const char* op : {"<>", "!="}) {
        SCOPED_TRACE(op);
        MemoryClient client;
        Connection db(SessionConfig{"us-east-1", ""}, client);
        seed_ne_table(db);
        auto rows = db.query(std::string("select * from ne where pk = 1 and sk ") + op + " 5;");
        ASSERT_TRUE(rows.has_value());
        EXPECT_EQ(sks(*rows), "1 2 3 4 6 7 8 9 ");
    }
}

TEST(MemoryClientNotEqual, SplitAcrossPagesKeepsEveryRow) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_ne_table(db);
    client.set_page_size(3);
    auto rows = db.query("select * from ne where pk = 1 and sk <> 5;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(sks(*rows), "1 2 3 4 6 7 8 9 ");
}

TEST(MemoryClientNotEqual, FilterSpellingsAgreeOnAMissingAttribute) {
    // sk 4 has no x: `x <> 40` and `x != 40` both keep it, as DynamoDB does
    // (ine-ne-missing / ine-bang-missing; ivecf-ne-s and ivecf-bang-ne-s).
    for (const char* op : {"<>", "!="}) {
        SCOPED_TRACE(op);
        MemoryClient client;
        Connection db(SessionConfig{"us-east-1", ""}, client);
        seed_ne_table(db);
        auto rows = db.query(std::string("select * from ne where pk = 1 and x ") + op + " 40;");
        ASSERT_TRUE(rows.has_value());
        EXPECT_EQ(sks(*rows), "1 2 3 4 5 6 7 8 9 ");
        auto split =
            db.query(std::string("select * from ne where pk = 1 and sk <> 5 and x ") + op + " 30;");
        ASSERT_TRUE(split.has_value());
        EXPECT_EQ(sks(*split), "1 2 4 6 7 8 9 ");
    }
}

TEST(MemoryClientNotEqual, BulkDeleteOverASplitCountsBothLegs) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    seed_ne_table(db);
    auto r = db.exec("delete from ne where pk = 1 and sk != 5;");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->render(), "DELETE (8 read, 8 modified, 0 ccf)\n");
    auto left = db.query("select * from ne where pk = 1;");
    ASSERT_TRUE(left.has_value());
    EXPECT_EQ(sks(*left), "5 ");
}

// ---- Transactions ----------------------------------------------------------

TEST(MemoryClientTxn, WriteTransactionCommits) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table t ( id string ) primary key ( id hash );").has_value());

    auto r = db.exec(
        "begin; "
        "insert into t ( id, v ) values ( \"x\", 1 ); "
        "insert into t ( id, v ) values ( \"y\", 2 ); "
        "commit;");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->error(), std::nullopt);

    auto rows = db.query("select * from t;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);
}

// A transactional Put must be stored under its own primary key.
// MemoryClient once computed that key in the same call that moved the row into
// the table, and on GCC x86_64 the move ran first, so every Put landed under
// one empty key. A row count misses that for a single Put; reading each item
// back by key, and replacing an existing item, show it.
TEST(MemoryClientTxn, TransactPutStoresEachItemUnderItsOwnKey) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table t ( id string ) primary key ( id hash );").has_value());
    ASSERT_TRUE(db.exec("insert into t ( id, v ) values ( \"x\", 1 );").has_value());

    // One transaction: REPLACE overwrites "x", INSERT adds "y".
    auto r = db.exec(
        "begin; "
        "replace into t ( id, v ) values ( \"x\", 10 ); "
        "insert into t ( id, v ) values ( \"y\", 20 ); "
        "commit;");
    ASSERT_TRUE(r.has_value());
    EXPECT_EQ(r->error(), std::nullopt);

    // Each item reads back by its key (GetItem) with the value its Put wrote.
    auto x = db.query("select * from t where id = \"x\";");
    ASSERT_TRUE(x.has_value());
    ASSERT_EQ(x->size(), 1u);
    EXPECT_EQ((*x)[0].get_int("v").value_or(-1), 10);
    auto y = db.query("select * from t where id = \"y\";");
    ASSERT_TRUE(y.has_value());
    ASSERT_EQ(y->size(), 1u);
    EXPECT_EQ((*y)[0].get_int("v").value_or(-1), 20);

    // The REPLACE overwrote "x" in place: two items, not three.
    auto rows = db.query("select * from t;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);
}

TEST(MemoryClientTxn, WriteTransactionConditionFailsAtomically) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table t ( id string ) primary key ( id hash );").has_value());
    ASSERT_TRUE(db.exec("insert into t ( id ) values ( \"x\" );").has_value());

    // One INSERT (attribute_not_exists guard) collides with the existing "x";
    // the whole transaction must roll back — "y" must NOT be created.
    auto r = db.exec(
        "begin; "
        "insert into t ( id ) values ( \"y\" ); "
        "insert into t ( id ) values ( \"x\" ); "
        "commit;");
    ASSERT_TRUE(r.has_value());
    EXPECT_TRUE(r->error().has_value());

    auto rows = db.query("select * from t where id = \"y\";");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 0u);  // atomic rollback: y not written
}

TEST(MemoryClientTxn, ReadTransactionReturnsItems) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table t ( id string ) primary key ( id hash );").has_value());
    ASSERT_TRUE(db.exec("insert into t ( id, v ) values ( \"x\", 1 );").has_value());
    ASSERT_TRUE(db.exec("insert into t ( id, v ) values ( \"y\", 2 );").has_value());

    auto r = db.exec(
        "begin; "
        "select * from t where id = \"x\"; "
        "select * from t where id = \"y\"; "
        "commit;");
    ASSERT_TRUE(r.has_value());
    ddbsh::Results& res = *r;
    EXPECT_EQ(res.error(), std::nullopt);

    // A read transaction (TransactGetItems) surfaces every inner GetItem in one
    // rows result set, in request order (x then y).
    ASSERT_EQ(res.kind(), ResultKind::rows);
    ASSERT_TRUE(res.next_row());
    EXPECT_EQ(res.column("id").as_string(), "x");
    ASSERT_TRUE(res.next_row());
    EXPECT_EQ(res.column("id").as_string(), "y");
    EXPECT_FALSE(res.next_row());
    EXPECT_FALSE(res.next_result());
}

// ---- Control-plane state round-trip ----------------------------------------

TEST(MemoryClientControlPlane, TtlRoundTrips) {
    MemoryClient client;
    ddbsh::CreateTableIn ct;
    ct.table_name = "t";
    ct.key_schema.hash = {"id"};
    ASSERT_TRUE(client.create_table(ct).has_value());

    ddbsh::DescribeTimeToLiveIn in{"t"};
    auto before = client.describe_time_to_live(in);
    ASSERT_TRUE(before.has_value());
    EXPECT_EQ(before->status, "DISABLED");

    ddbsh::UpdateTimeToLiveIn up;
    up.table_name = "t";
    up.enabled = true;
    up.attribute_name = "expires";
    ASSERT_TRUE(client.update_time_to_live(up).has_value());

    auto after = client.describe_time_to_live(in);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->status, "ENABLED");
    EXPECT_EQ(after->attribute_name, "expires");
}

TEST(MemoryClientControlPlane, PitrRoundTrips) {
    MemoryClient client;
    ddbsh::CreateTableIn ct;
    ct.table_name = "t";
    ct.key_schema.hash = {"id"};
    ASSERT_TRUE(client.create_table(ct).has_value());

    ddbsh::UpdateContinuousBackupsIn up;
    up.table_name = "t";
    up.enabled = true;
    ASSERT_TRUE(client.update_continuous_backups(up).has_value());

    ddbsh::DescribeContinuousBackupsIn in{"t"};
    auto after = client.describe_continuous_backups(in);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->pitr_status, "ENABLED");
}

TEST(MemoryClientControlPlane, DeletionProtectionRoundTrips) {
    MemoryClient client;
    ddbsh::CreateTableIn ct;
    ct.table_name = "t";
    ct.key_schema.hash = {"id"};
    ASSERT_TRUE(client.create_table(ct).has_value());

    ddbsh::UpdateTableIn up;
    up.table_name = "t";
    up.deletion_protection = true;
    ASSERT_TRUE(client.update_table(up).has_value());

    ddbsh::DescribeTableIn in{"t"};
    auto desc = client.describe_table(in);
    ASSERT_TRUE(desc.has_value());
    EXPECT_TRUE(desc->deletion_protection_enabled);
}

TEST(MemoryClientControlPlane, AttributeDefinitionsRoundTrip) {
    MemoryClient client;
    ddbsh::CreateTableIn ct;
    ct.table_name = "t";
    ct.key_schema.hash = {"pk"};
    ct.key_schema.range = {"sk"};
    ct.attribute_definitions = {{"pk", ddbsh::ScalarType::n}, {"sk", ddbsh::ScalarType::b}};
    ASSERT_TRUE(client.create_table(ct).has_value());

    auto desc = client.describe_table(ddbsh::DescribeTableIn{"t"});
    ASSERT_TRUE(desc.has_value());
    ASSERT_EQ(desc->attribute_definitions.size(), 2u);
    EXPECT_EQ(desc->attribute_definitions[0].name, "pk");
    EXPECT_EQ(desc->attribute_definitions[0].type, ddbsh::ScalarType::n);
    EXPECT_EQ(desc->attribute_definitions[1].name, "sk");
    EXPECT_EQ(desc->attribute_definitions[1].type, ddbsh::ScalarType::b);

    // An UpdateTable that defines a new GSI key adds it; one already defined
    // keeps its type.
    ddbsh::UpdateTableIn up;
    up.table_name = "t";
    up.attribute_definitions = {{"g", ddbsh::ScalarType::s}, {"pk", ddbsh::ScalarType::s}};
    ASSERT_TRUE(client.update_table(up).has_value());
    desc = client.describe_table(ddbsh::DescribeTableIn{"t"});
    ASSERT_TRUE(desc.has_value());
    ASSERT_EQ(desc->attribute_definitions.size(), 3u);
    EXPECT_EQ(desc->attribute_definitions[0].type, ddbsh::ScalarType::n);
    EXPECT_EQ(desc->attribute_definitions[2].name, "g");
    EXPECT_EQ(desc->attribute_definitions[2].type, ddbsh::ScalarType::s);
}

TEST(MemoryClientControlPlane, DeclaredKeyTypesReachThePlanner) {
    // A string literal against a Number sort key is no key condition: with
    // the declared type the planner does not split `sk <> "10"` into two
    // key-condition legs, and the filter keeps both rows (a Number is never
    // equal to a String).
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(
        db.exec("create table kt ( pk number, sk number ) primary key ( pk hash, sk range );")
            .has_value());
    ASSERT_TRUE(db.exec("insert into kt ( pk, sk ) values ( 1, 10 ), ( 1, 2 );").has_value());
    auto rows = db.query("select * from kt where pk = 1 and sk <> \"10\";");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 2u);
}

// ---- Keys, numbers and binaries ---------------------------------------------

using ddbsh::Value;

// Create table `name` with the given hash and optional range key directly on
// the client.
void create_raw(MemoryClient& client, const std::string& name, const std::string& hash,
                const std::string& range = "") {
    ddbsh::CreateTableIn ct;
    ct.table_name = name;
    ct.key_schema.hash = {hash};
    if (!range.empty()) {
        ct.key_schema.range = {range};
    }
    ASSERT_TRUE(client.create_table(ct).has_value());
}

void put_raw(MemoryClient& client, const std::string& table, ddbsh::ValueMap item) {
    ddbsh::PutItemIn put;
    put.table_name = table;
    put.item = std::move(item);
    ASSERT_TRUE(client.put_item(put).has_value());
}

std::size_t scan_count(MemoryClient& client, const std::string& table,
                       std::optional<std::string> filter = std::nullopt,
                       ddbsh::ValueMap values = {}) {
    ddbsh::ScanIn scan;
    scan.table_name = table;
    scan.filter_expression = std::move(filter);
    scan.expression_attribute_names = {{"#a", "n"}};
    scan.expression_attribute_values = std::move(values);
    auto out = client.scan(scan);
    EXPECT_TRUE(out.has_value());
    return out.has_value() ? out->items.size() : 0;
}

TEST(MemoryClientKeys, KeyBytesThatLookLikeSeparatorsDoNotCollide) {
    MemoryClient client;
    create_raw(client, "ck", "pk", "sk");
    const std::string sep = "\x1f";
    put_raw(client, "ck",
            {{"pk", Value::string_value("a")}, {"sk", Value::string_value("x" + sep + "sk=S:y")}});
    put_raw(client, "ck",
            {{"pk", Value::string_value("a" + sep + "sk=S:x")}, {"sk", Value::string_value("y")}});
    EXPECT_EQ(scan_count(client, "ck"), 2u);

    ddbsh::GetItemIn get;
    get.table_name = "ck";
    get.key = {{"pk", Value::string_value("a" + sep + "sk=S:x")}, {"sk", Value::string_value("y")}};
    auto got = client.get_item(get);
    ASSERT_TRUE(got.has_value());
    ASSERT_TRUE(got->item.has_value());
    EXPECT_EQ(got->item->attributes[1].second.s, "y");
}

// With seg() writing no length prefix, both keys would encode as pkSaskSbskSc.
TEST(MemoryClientKeys, KeyBytesThatLookLikeEncodingsDoNotCollide) {
    MemoryClient client;
    create_raw(client, "ek", "pk", "sk");
    put_raw(client, "ek", {{"pk", Value::string_value("askSb")}, {"sk", Value::string_value("c")}});
    put_raw(client, "ek", {{"pk", Value::string_value("a")}, {"sk", Value::string_value("bskSc")}});
    EXPECT_EQ(scan_count(client, "ek"), 2u);
}

// With seg() writing no length prefix, both sets would encode as SS2:abc.
TEST(MemoryClientKeys, SetElementsDoNotRunTogether) {
    MemoryClient client;
    create_raw(client, "se", "id");
    put_raw(client, "se",
            {{"id", Value::string_value("a")}, {"n", Value::string_set({"ab", "c"})}});
    EXPECT_EQ(scan_count(client, "se", "#a = :v", {{":v", Value::string_set({"a", "bc"})}}), 0u);
    EXPECT_EQ(scan_count(client, "se", "#a = :v", {{":v", Value::string_set({"c", "ab"})}}), 1u);
}

Value list_of(Value element) {
    Value v;
    v.type = Value::Type::L;
    v.list.push_back(std::move(element));
    return v;
}

Value map_of(const std::string& name, Value member) {
    Value v;
    v.type = Value::Type::M;
    v.map.emplace_back(name, std::move(member));
    return v;
}

// With seg() writing no length prefix for a map name, both maps would encode
// as M1:a9:L1:4:S1:x.
TEST(MemoryClientKeys, MapNamesDoNotRunTogether) {
    MemoryClient client;
    create_raw(client, "mn", "id");
    put_raw(
        client, "mn",
        {{"id", Value::string_value("a")}, {"n", map_of("a", list_of(Value::string_value("x")))}});
    EXPECT_EQ(
        scan_count(client, "mn", "#a = :v", {{":v", map_of("a9:L1:", Value::string_value("x"))}}),
        0u);
    EXPECT_EQ(scan_count(client, "mn", "#a = :v",
                         {{":v", map_of("a", list_of(Value::string_value("x")))}}),
              1u);
}

// With seg() writing no length prefix for a string, both lists would encode
// as L1:7:SS1:1:a.
TEST(MemoryClientKeys, StringsDoNotReadAsSets) {
    MemoryClient client;
    create_raw(client, "ls", "id");
    put_raw(client, "ls",
            {{"id", Value::string_value("a")}, {"n", list_of(Value::string_value("S1:1:a"))}});
    EXPECT_EQ(scan_count(client, "ls", "#a = :v", {{":v", list_of(Value::string_set({"a"}))}}), 0u);
    EXPECT_EQ(scan_count(client, "ls", "#a = :v", {{":v", list_of(Value::string_value("S1:1:a"))}}),
              1u);
}

// With seg() writing no length prefix for a binary, both lists would encode
// as L1:5:BOOL1.
TEST(MemoryClientKeys, BinariesDoNotReadAsBooleans) {
    MemoryClient client;
    create_raw(client, "lb", "id");
    put_raw(client, "lb",
            {{"id", Value::string_value("a")}, {"n", list_of(Value::binary_value("OOL1"))}});
    EXPECT_EQ(scan_count(client, "lb", "#a = :v", {{":v", list_of(Value::bool_value(true))}}), 0u);
    EXPECT_EQ(scan_count(client, "lb", "#a = :v", {{":v", list_of(Value::binary_value("OOL1"))}}),
              1u);
}

// With seg() writing no length prefix for a key name, both keys would encode
// as pk10:S7:X4:S1:a. The get with the other name may fail or find no item.
TEST(MemoryClientKeys, KeyNamesDoNotRunTogether) {
    MemoryClient client;
    create_raw(client, "kn", "pk");
    put_raw(client, "kn", {{"pk", Value::string_value("X4:S1:a")}});
    ddbsh::GetItemIn get;
    get.table_name = "kn";
    get.key = {{"pk10:S7:X", Value::string_value("a")}};
    auto got = client.get_item(get);
    EXPECT_TRUE(!got.has_value() || !got->item.has_value());
    get.key = {{"pk", Value::string_value("X4:S1:a")}};
    got = client.get_item(get);
    ASSERT_TRUE(got.has_value());
    EXPECT_TRUE(got->item.has_value());
}

TEST(MemoryClientKeys, KeyAttributeOrderDoesNotMatter) {
    MemoryClient client;
    create_raw(client, "ok", "pk", "sk");
    put_raw(client, "ok", {{"pk", Value::string_value("p")}, {"sk", Value::string_value("s")}});
    ddbsh::GetItemIn get;
    get.table_name = "ok";
    get.key = {{"sk", Value::string_value("s")}, {"pk", Value::string_value("p")}};
    auto got = client.get_item(get);
    ASSERT_TRUE(got.has_value());
    EXPECT_TRUE(got->item.has_value());
}

TEST(MemoryClientNumbers, CompareExactlyBeyondDoublePrecision) {
    MemoryClient client;
    Connection db(SessionConfig{"us-east-1", ""}, client);
    ASSERT_TRUE(db.exec("create table nk ( pk number ) primary key ( pk hash );").has_value());
    ASSERT_TRUE(db.exec("insert into nk ( pk ) values ( 12345678901234567890 ), "
                        "( 12345678901234567891 );")
                    .has_value());
    EXPECT_EQ(scan_count(client, "nk"), 2u);
    auto rows = db.query("select * from nk where pk > 12345678901234567890;");
    ASSERT_TRUE(rows.has_value());
    EXPECT_EQ(rows->size(), 1u);
}

TEST(MemoryClientNumbers, SpellingsOfOneNumberAreOneKey) {
    MemoryClient client;
    create_raw(client, "nk", "pk");
    put_raw(client, "nk", {{"pk", Value::number_value("1")}});
    for (const char* spelling : {"1", "1.0", "1E0", "0.1e1", "+1", "01.000"}) {
        SCOPED_TRACE(spelling);
        ddbsh::GetItemIn get;
        get.table_name = "nk";
        get.key = {{"pk", Value::number_value(spelling)}};
        auto got = client.get_item(get);
        ASSERT_TRUE(got.has_value());
        EXPECT_TRUE(got->item.has_value());
    }
    put_raw(client, "nk", {{"pk", Value::number_value("1.00")}});  // replaces, not adds
    EXPECT_EQ(scan_count(client, "nk"), 1u);
    ddbsh::GetItemIn get;
    get.table_name = "nk";
    get.key = {{"pk", Value::number_value("10")}};
    auto got = client.get_item(get);
    ASSERT_TRUE(got.has_value());
    EXPECT_FALSE(got->item.has_value());
}

TEST(MemoryClientNumbers, FilterComparesByValue) {
    MemoryClient client;
    create_raw(client, "nf", "id");
    const char* ns[] = {"-1.5", "0", "-0.0", "0.5", "100", "2"};
    int id = 0;
    for (const char* n : ns) {
        put_raw(client, "nf",
                {{"id", Value::number_value(std::to_string(id++))}, {"n", Value::number_value(n)}});
    }
    EXPECT_EQ(scan_count(client, "nf", "#a = :v", {{":v", Value::number_value("1E2")}}), 1u);
    EXPECT_EQ(scan_count(client, "nf", "#a = :v", {{":v", Value::number_value("0")}}), 2u);
    EXPECT_EQ(scan_count(client, "nf", "#a < :v", {{":v", Value::number_value("0")}}), 1u);
    EXPECT_EQ(scan_count(client, "nf", "#a > :v", {{":v", Value::number_value("-2")}}), 6u);
    EXPECT_EQ(scan_count(client, "nf", "#a > :v", {{":v", Value::number_value("1.99")}}), 2u);
    EXPECT_EQ(scan_count(client, "nf", "#a < :v", {{":v", Value::number_value("-1.4")}}), 1u);
    EXPECT_EQ(scan_count(client, "nf", "#a IN ( :v , :w )",
                         {{":v", Value::number_value("2.0")}, {":w", Value::number_value("5E-1")}}),
              2u);
}

TEST(MemoryClientNumbers, NumberSetsCompareByValue) {
    MemoryClient client;
    create_raw(client, "ns", "id");
    put_raw(client, "ns",
            {{"id", Value::string_value("a")}, {"n", Value::number_set({"1", "20"})}});
    EXPECT_EQ(scan_count(client, "ns", "#a = :v", {{":v", Value::number_set({"2E1", "1.0"})}}), 1u);
    EXPECT_EQ(
        scan_count(client, "ns", "contains ( #a , :v )", {{":v", Value::number_value("1E1")}}), 0u);
    EXPECT_EQ(
        scan_count(client, "ns", "contains ( #a , :v )", {{":v", Value::number_value("2E1")}}), 1u);
}

TEST(MemoryClientBinary, SortKeyComparesBytes) {
    MemoryClient client;
    create_raw(client, "bk", "pk", "sk");
    put_raw(client, "bk", {{"pk", Value::string_value("p")}, {"sk", Value::binary_value("/w==")}});
    put_raw(client, "bk", {{"pk", Value::string_value("p")}, {"sk", Value::binary_value("AA==")}});
    ddbsh::QueryIn q;
    q.table_name = "bk";
    q.key_condition_expression = "#p = :p AND #s > :s";
    q.expression_attribute_names = {{"#p", "pk"}, {"#s", "sk"}};
    q.expression_attribute_values = {{":p", Value::string_value("p")},
                                     {":s", Value::binary_value("AA==")}};
    auto out = client.query(q);
    ASSERT_TRUE(out.has_value());
    ASSERT_EQ(out->items.size(), 1u);
    EXPECT_EQ(out->items[0].attributes[1].second.s, "/w==");  // 0xFF > 0x00
}

TEST(MemoryClientBinary, BeginsWithComparesBytes) {
    MemoryClient client;
    create_raw(client, "bb", "pk", "sk");
    put_raw(client, "bb", {{"pk", Value::string_value("p")}, {"sk", Value::binary_value("AA==")}});
    put_raw(client, "bb", {{"pk", Value::string_value("p")}, {"sk", Value::binary_value("AAE=")}});
    put_raw(client, "bb", {{"pk", Value::string_value("p")}, {"sk", Value::binary_value("AQ==")}});
    ddbsh::QueryIn q;
    q.table_name = "bb";
    q.key_condition_expression = "#p = :p AND begins_with(#s, :s)";
    q.expression_attribute_names = {{"#p", "pk"}, {"#s", "sk"}};
    q.expression_attribute_values = {{":p", Value::string_value("p")},
                                     {":s", Value::binary_value("AA==")}};
    auto out = client.query(q);
    ASSERT_TRUE(out.has_value());
    EXPECT_EQ(out->items.size(), 2u);  // 0x00 and 0x00 0x01, not 0x01

    ddbsh::ScanIn scan;
    scan.table_name = "bb";
    scan.filter_expression = "begins_with ( #s , :s )";
    scan.expression_attribute_names = {{"#s", "sk"}};
    scan.expression_attribute_values = {{":s", Value::binary_value("AA==")}};
    auto filtered = client.scan(scan);
    ASSERT_TRUE(filtered.has_value());
    EXPECT_EQ(filtered->items.size(), 2u);
}

TEST(MemoryClientBinary, TextThatDoesNotParseComparesAsText) {
    // Not standard base64 (bad length, a bad character, padding in the
    // middle), and not a number: each compares as its text.
    MemoryClient client;
    create_raw(client, "bt", "id");
    put_raw(client, "bt", {{"id", Value::string_value("1")}, {"n", Value::binary_value("QQ")}});
    put_raw(client, "bt", {{"id", Value::string_value("2")}, {"n", Value::binary_value("Q*==")}});
    put_raw(client, "bt", {{"id", Value::string_value("3")}, {"n", Value::binary_value("Q=Q=")}});
    put_raw(client, "bt", {{"id", Value::string_value("4")}, {"n", Value::number_value("1e")}});
    EXPECT_EQ(scan_count(client, "bt", "#a = :v", {{":v", Value::binary_value("QQ")}}), 1u);
    // "QQ" and "Q=Q=" sort after "Q+" byte by byte; "Q*==" before it.
    EXPECT_EQ(scan_count(client, "bt", "#a > :v", {{":v", Value::binary_value("Q+")}}), 2u);
    EXPECT_EQ(scan_count(client, "bt", "#a = :v", {{":v", Value::number_value("1e")}}), 1u);
    EXPECT_EQ(scan_count(client, "bt", "#a = :v", {{":v", Value::number_value("1")}}), 0u);
}

}  // namespace
