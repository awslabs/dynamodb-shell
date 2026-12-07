// Copyright 2026 ddbsh reimplementation contributors.
// SPDX-License-Identifier: Apache-2.0
//
// logical_expression.hpp — abstract base for the WHERE-clause expression tree.
//
// PRIVATE engine header (not installed). SDK-free port of the original
// expressions/logical_expression.hpp (CLogicalExpression). The tree is both
// the parsed representation of a WHERE clause (built by the grammar) and the
// planner input that decides GetItem/Query/Scan and renders the
// KeyConditionExpression / FilterExpression / ConditionExpression strings.
//
// Ownership: children are held by std::unique_ptr (RAII), replacing the
// original's manual `new`/`delete` and its NEW/FREE leak tracker. This also
// removes the double-free hazard in the AND/OR flatten factories (v0.8.1 left
// the spliced children owned twice; commit 7dba487 later cleared the list by
// hand).
//
// Template-method pattern (preserved from the original): the public
// serialize() / query_*_expression() / update_delete_condition_check()
// methods wrap the private do_* virtuals and wrap the result in `NOT (...)`
// when the node is negated and the inner result is non-empty.
//
// No assert()/abort()/exit() on user- or data-derived conditions: failures are
// returned as an Error.

#ifndef DDBSH_SRC_EXPRESSIONS_LOGICAL_EXPRESSION_HPP
#define DDBSH_SRC_EXPRESSIONS_LOGICAL_EXPRESSION_HPP

#include <map>
#include <string>
#include <vector>

#include "ddbsh/value.hpp"
#include "expressions/symbol_table.hpp"

namespace ddbsh::engine {

/// A primary-key map (attribute name -> Value) for GetItem/Update/Delete keys.
using KeyMap = std::map<std::string, Value>;

/// The key attributes a WHERE tree is evaluated against for a Query (this
/// generalizes the original's scalar pk/rk pair to ordered lists for composite
/// GSI keys). `pk` is every partition-key attribute; `sk` is the gap-free
/// sort-key PREFIX that is key-condition-eligible for this clause (computed by
/// Where::plan_query). A leaf renders into the KeyConditionExpression iff its
/// lhs is in pk ∪ sk, else into the FilterExpression. A single-attribute key
/// reduces to `pk == {p}`, `sk == {}` or `{r}` — byte-identical to the old
/// scalar path.
///
/// A not-equal split: when the clause's only predicate
/// on the last sort-key prefix attribute is a not-equal and
/// split_on_not_equal accepts it (see there), the Query is issued
/// twice, once for each side of the value. `ne_split` names that attribute;
/// `leg` says which side this rendering is for (`lower` renders `#sk < :v`,
/// `upper` renders `#sk > :v`). The defaults (no split) keep every other call
/// site's meaning.
enum class NeLeg { none, lower, upper };

struct KeySchemaView {
    const std::vector<std::string>& pk;
    const std::vector<std::string>& sk;
    const std::string* ne_split = nullptr;
    NeLeg leg = NeLeg::none;
};

/// Membership test: is `name` one of the attributes in `list`?
inline bool key_contains(const std::vector<std::string>& list, const std::string& name) {
    for (const auto& entry : list) {
        if (entry == name) {
            return true;
        }
    }
    return false;
}

class LogicalExpression {
public:
    LogicalExpression() = default;
    virtual ~LogicalExpression() = default;

    LogicalExpression(const LogicalExpression&) = delete;
    LogicalExpression& operator=(const LogicalExpression&) = delete;

    // ---- serialization (template methods wrapping the do_* virtuals) -------

    /// Serialize to an expression string. A null symbol table renders literal
    /// values (the no-symbol-table path); a non-null table collects
    /// `#a`/`:v` aliases and the string carries the tokens.
    std::string serialize(SymbolTable* st) {
        return m_negate ? "NOT (" + do_serialize(st) + ")" : do_serialize(st);
    }

    std::string query_key_condition_expression(const KeySchemaView& ks, SymbolTable* st) {
        std::string rv = do_query_key_condition_expression(ks, st);
        if (!rv.empty()) {
            return negate_in_key_condition() ? "NOT (" + rv + ")" : rv;
        }
        return rv;
    }

    std::string query_filter_expression(const KeySchemaView& ks, SymbolTable* st) {
        std::string rv = do_query_filter_expression(ks, st);
        if (!rv.empty()) {
            return m_negate ? "NOT (" + rv + ")" : rv;
        }
        return rv;
    }

    std::string update_delete_condition_check(const std::string& pk, const std::string& rk,
                                              SymbolTable* st, bool top) {
        std::string rv = do_update_delete_condition_check(pk, rk, st, top);
        if (!rv.empty()) {
            return m_negate ? "NOT (" + rv + ")" : rv;
        }
        return rv;
    }

    // ---- negation / grouping state -----------------------------------------

    bool is_negated() const { return m_negate; }
    void negate() { m_negate = !m_negate; }
    void set_paren_group() { m_parens = true; }
    bool is_paren_group() const { return m_parens; }

    /// The concrete node kind, used by the AND/OR flatten factories. Set by
    /// each subclass constructor.
    const std::string& type() const { return m_node_type; }

    // ---- capability / counting probes --------------------------------------

    /// Count of non-conjunction nodes (AND/OR override to recurse).
    virtual int count() const { return 1; }
    /// Count of nodes whose left-hand side equals `lhs`.
    virtual int count(const std::string& lhs) const = 0;
    /// Count of nodes that contribute a GetItem/Update/Delete key component for
    /// `lhs` (a non-negated `=`). Overridden in comparison and AND.
    virtual int count_gud_key(const std::string& /*lhs*/) const { return 0; }
    /// The key map for a GetItem/Update/Delete (comparison and AND override).
    virtual KeyMap get_gud_key(const std::string& /*pk*/, const std::string& /*rk*/) const {
        return {};
    }
    /// The right-hand value of a not-equal on `lhs` (`lhs <> v`, `lhs != v`,
    /// `NOT lhs = v`) that is a conjunct of the top-level, non-negated AND
    /// chain, or nullptr. A not-equal under OR or a negated AND is never
    /// found. The planner uses it to split a Query on a sort-key not-equal
    /// into two Queries. Overridden in comparison and AND.
    virtual const Value* ne_key_value(const std::string& /*lhs*/) const { return nullptr; }

    /// True if the whole subtree is legal inside a Query for the given key
    /// schema; AND/OR descend, leaves answer for their own lhs. The view
    /// carries the partition-key list and the eligible sort-key prefix.
    bool query_safe(const KeySchemaView& ks) const { return do_query_safe(ks); }

    // ---- prepared-statement parameter binding -------------------------------

    /// Collect pointers to every unresolved parameter-marker Value slot
    /// (Value::param_ordinal > 0) in this subtree, recursing into nested L/M
    /// containers. The prepared-statement facility resolves the `?` markers in
    /// place through these pointers before execution. Default: no slots —
    /// leaves carrying a Value override; AND/OR recurse into their children.
    virtual void collect_param_slots(std::vector<Value*>& out) { (void)out; }

    /// Push the marker slots reachable from `v` — `v` itself when it is a
    /// marker, else any markers nested inside its L/M container. Shared by the
    /// leaf overrides so a marker inside `[?, ?]` or `{k: ?}` is reached too.
    static void collect_value_slots(Value& v, std::vector<Value*>& out) {
        if (v.param_ordinal > 0) {
            out.push_back(&v);
            return;
        }
        for (auto& element : v.list) {
            collect_value_slots(element, out);
        }
        for (auto& entry : v.map) {
            collect_value_slots(entry.second, out);
        }
    }

protected:
    /// Whether query_key_condition_expression wraps this node's key condition
    /// in `NOT (...)`. Default: when the node is negated (the original's
    /// template method). A comparison overrides it so a not-equal split leg
    /// and a `NOT x <> v` key equality render without the wrapper.
    virtual bool negate_in_key_condition() const { return m_negate; }

    bool m_negate = false;
    bool m_parens = false;
    std::string m_node_type;

private:
    virtual std::string do_serialize(SymbolTable* st) = 0;
    virtual std::string do_query_key_condition_expression(const KeySchemaView& ks,
                                                          SymbolTable* st) = 0;
    virtual std::string do_query_filter_expression(const KeySchemaView& ks, SymbolTable* st) = 0;
    virtual std::string do_update_delete_condition_check(const std::string& pk,
                                                         const std::string& rk, SymbolTable* st,
                                                         bool top) = 0;
    virtual bool do_query_safe(const KeySchemaView& ks) const = 0;
};

}  // namespace ddbsh::engine

#endif  // DDBSH_SRC_EXPRESSIONS_LOGICAL_EXPRESSION_HPP
