// ============================================================================
//  ezsql.hpp — a small SQL-like query language for the ezdb database.
//
//  Supported statements (keywords are case-insensitive):
//
//    SELECT * FROM users
//    SELECT name, age FROM users WHERE age >= 18 ORDER BY name LIMIT 10
//    SELECT users.name, orders.total
//        FROM orders
//        JOIN users ON orders.user_id = users.id
//        WHERE users.city = 'Bologna' AND orders.total > 100
//
//    INSERT INTO users (name, age) VALUES ('Anna', 30)
//    UPDATE users SET age = 31 WHERE name = 'Anna'
//    DELETE FROM users WHERE id = 3
//
//    CREATE TABLE orders (total, user_id REFERENCES users)
//    DROP TABLE orders
//
//  How it works, in three stages (like every real database):
//    1. TOKENIZER  — splits the text into words, numbers, strings, symbols
//    2. PARSER     — checks the grammar and extracts the parts of the command
//    3. EXECUTOR   — runs the command against the ezdb::Database
// ============================================================================

#pragma once

#include "ezdb.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <vector>

namespace ezsql {

// The answer to any query: either an error, or a message (for INSERT/UPDATE/
// DELETE/CREATE/DROP), or a grid of columns and rows (for SELECT).
struct QueryResult {
    bool ok = true;
    std::string error;
    std::string message;
    std::vector<std::string> columns;
    std::vector<std::vector<std::string>> rows;
};

// ---------------------------------------------------------------------------
// Stage 1: the tokenizer.
// ---------------------------------------------------------------------------
namespace detail {

struct Token {
    std::string text;
    bool isString = false;  // was it written in 'quotes'?
    bool isNumber = false;
};

inline std::string toUpper(std::string text) {
    for (char& c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text;
}

inline std::vector<Token> tokenize(const std::string& sql) {
    std::vector<Token> tokens;
    size_t i = 0;
    while (i < sql.size()) {
        char c = sql[i];

        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }

        // 'text in quotes'  (two quotes '' mean a literal quote)
        if (c == '\'') {
            std::string value;
            ++i;
            while (i < sql.size()) {
                if (sql[i] == '\'' && i + 1 < sql.size() && sql[i + 1] == '\'') {
                    value += '\''; i += 2;
                } else if (sql[i] == '\'') {
                    ++i; break;
                } else {
                    value += sql[i]; ++i;
                }
            }
            tokens.push_back({value, true, false});
            continue;
        }

        // numbers: 42, 3.14, -7
        if (std::isdigit(static_cast<unsigned char>(c)) ||
            (c == '-' && i + 1 < sql.size() && std::isdigit(static_cast<unsigned char>(sql[i + 1])))) {
            std::string value(1, c);
            ++i;
            while (i < sql.size() && (std::isdigit(static_cast<unsigned char>(sql[i])) || sql[i] == '.')) {
                value += sql[i]; ++i;
            }
            tokens.push_back({value, false, true});
            continue;
        }

        // words: SELECT, users, orders.user_id
        if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
            std::string value;
            while (i < sql.size() && (std::isalnum(static_cast<unsigned char>(sql[i])) ||
                                      sql[i] == '_' || sql[i] == '.')) {
                value += sql[i]; ++i;
            }
            tokens.push_back({value, false, false});
            continue;
        }

        // two-character operators: != <> <= >=
        if (i + 1 < sql.size()) {
            std::string pair = sql.substr(i, 2);
            if (pair == "!=" || pair == "<>" || pair == "<=" || pair == ">=") {
                tokens.push_back({pair == "<>" ? "!=" : pair, false, false});
                i += 2;
                continue;
            }
        }

        // single-character symbols: ( ) , ; * = < >
        if (std::string("(),;*=<>").find(c) != std::string::npos) {
            tokens.push_back({std::string(1, c), false, false});
            ++i;
            continue;
        }

        throw std::runtime_error("Unexpected character '" + std::string(1, c) + "' in query.");
    }
    return tokens;
}

// ---------------------------------------------------------------------------
// Stage 2 + 3: parser and executor combined, one function per statement.
// ---------------------------------------------------------------------------

// One side of a comparison: either a fixed value ('Anna', 42)
// or the name of a column (users.name, age).
struct Operand {
    bool isLiteral;
    std::string text;
};

// One comparison, e.g.  users.age >= 18 , possibly glued to the previous
// one with AND / OR.
struct Condition {
    Operand left;
    std::string op;        // = != < <= > >=
    Operand right;
    std::string connector; // "AND", "OR", or "" for the first condition
};

// The parser walks through the token list with a moving position.
class Parser {
public:
    explicit Parser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

    bool atEnd() const {
        return pos_ >= tokens_.size() || (!tokens_[pos_].isString && tokens_[pos_].text == ";");
    }

    const Token& peek() const {
        if (pos_ >= tokens_.size()) throw std::runtime_error("Query ended unexpectedly.");
        return tokens_[pos_];
    }

    Token next() {
        Token token = peek();
        ++pos_;
        return token;
    }

    // If the next token is this keyword, consume it and return true.
    bool accept(const std::string& keyword) {
        if (pos_ < tokens_.size() && !tokens_[pos_].isString &&
            toUpper(tokens_[pos_].text) == keyword) {
            ++pos_;
            return true;
        }
        return false;
    }

    // The next token MUST be this keyword/symbol, otherwise fail with a message.
    void expect(const std::string& keyword) {
        if (!accept(keyword)) {
            std::string found = (pos_ < tokens_.size()) ? tokens_[pos_].text : "end of query";
            throw std::runtime_error("Expected " + keyword + " but found '" + found + "'.");
        }
    }

    // A plain name, like a table or column name.
    std::string identifier(const std::string& what) {
        if (pos_ >= tokens_.size() || tokens_[pos_].isString || tokens_[pos_].isNumber ||
            !std::isalpha(static_cast<unsigned char>(tokens_[pos_].text[0]))) {
            throw std::runtime_error("Expected a " + what + " name.");
        }
        return next().text;
    }

    Operand operand() {
        const Token& token = peek();
        if (token.isString || token.isNumber) return {true, next().text};
        return {false, identifier("column")};
    }

    std::string comparisonOperator() {
        const Token& token = peek();
        static const std::vector<std::string> ops = {"=", "!=", "<=", ">=", "<", ">"};
        if (std::find(ops.begin(), ops.end(), token.text) != ops.end() && !token.isString) {
            return next().text;
        }
        throw std::runtime_error("Expected a comparison operator (=, !=, <, <=, >, >=).");
    }

    // WHERE cond [AND cond] [OR cond] ...  (evaluated left to right)
    std::vector<Condition> whereClause() {
        std::vector<Condition> conditions;
        std::string connector;
        do {
            Condition condition;
            condition.connector = connector;
            condition.left = operand();
            condition.op = comparisonOperator();
            condition.right = operand();
            conditions.push_back(condition);
            if (accept("AND"))      connector = "AND";
            else if (accept("OR"))  connector = "OR";
            else break;
        } while (true);
        return conditions;
    }

private:
    std::vector<Token> tokens_;
    size_t pos_ = 0;
};

// A "wide row" used during SELECT: every value is stored under the full
// name "table.column", so joined tables never clash.
using WideRow = std::map<std::string, std::string>;

// Find a column inside a wide row. Accepts "users.name" or just "name"
// (as long as only one table has a column with that name).
inline std::string resolveColumn(const WideRow& row, const std::string& name) {
    if (name.find('.') != std::string::npos) {
        auto it = row.find(name);
        if (it == row.end()) throw std::runtime_error("Unknown column '" + name + "'.");
        return it->second;
    }
    const std::string suffix = "." + name;
    const std::string* found = nullptr;
    for (const auto& [key, value] : row) {
        if (key.size() > suffix.size() &&
            key.compare(key.size() - suffix.size(), suffix.size(), suffix) == 0) {
            if (found) throw std::runtime_error(
                "Column '" + name + "' is ambiguous — write table.column instead.");
            found = &value;
        }
    }
    if (!found) throw std::runtime_error("Unknown column '" + name + "'.");
    return *found;
}

inline bool isNumeric(const std::string& text) {
    if (text.empty()) return false;
    char* end = nullptr;
    std::strtod(text.c_str(), &end);
    return end == text.c_str() + text.size();
}

// Compare two values: as numbers when both look like numbers, as text otherwise.
inline bool compareValues(const std::string& a, const std::string& op, const std::string& b) {
    int result;  // negative, zero or positive — like a referee's verdict
    if (isNumeric(a) && isNumeric(b)) {
        double da = std::stod(a), db = std::stod(b);
        result = (da < db) ? -1 : (da > db) ? 1 : 0;
    } else {
        result = a.compare(b);
    }
    if (op == "=")  return result == 0;
    if (op == "!=") return result != 0;
    if (op == "<")  return result < 0;
    if (op == "<=") return result <= 0;
    if (op == ">")  return result > 0;
    return result >= 0;  // ">="
}

inline std::string operandValue(const WideRow& row, const Operand& operand) {
    return operand.isLiteral ? operand.text : resolveColumn(row, operand.text);
}

// Evaluate a WHERE clause on one row, left to right.
inline bool matchesConditions(const WideRow& row, const std::vector<Condition>& conditions) {
    if (conditions.empty()) return true;
    bool result = true;
    for (const Condition& condition : conditions) {
        bool value = compareValues(operandValue(row, condition.left), condition.op,
                                   operandValue(row, condition.right));
        if (condition.connector == "OR")       result = result || value;
        else if (condition.connector == "AND") result = result && value;
        else                                    result = value;
    }
    return result;
}

// Turn one table's records into wide rows ("table.column" keys).
inline std::vector<WideRow> tableToWideRows(const ezdb::Table& table) {
    std::vector<WideRow> rows;
    for (const ezdb::Record& record : table.selectAll()) {
        WideRow row;
        for (const auto& [column, value] : record) {
            row[table.name() + "." + column] = value;
        }
        rows.push_back(row);
    }
    return rows;
}

inline ezdb::Table& requireTable(ezdb::Database& db, const std::string& name) {
    ezdb::Table* table = db.getTable(name);
    if (!table) throw std::runtime_error("Table '" + name + "' does not exist.");
    return *table;
}

// ---------------------------- SELECT ----------------------------
inline QueryResult runSelect(ezdb::Database& db, Parser& parser) {
    // The list of requested columns ("*" means: all of them).
    std::vector<std::string> requested;
    bool selectAll = parser.accept("*");
    if (!selectAll) {
        do {
            requested.push_back(parser.identifier("column"));
        } while (parser.accept(","));
    }

    parser.expect("FROM");
    std::vector<std::string> tableOrder;              // tables in FROM/JOIN order
    tableOrder.push_back(parser.identifier("table"));
    std::vector<WideRow> rows = tableToWideRows(requireTable(db, tableOrder[0]));

    // JOIN table ON left = right  — combine every pair of rows that matches.
    while (parser.accept("JOIN")) {
        std::string joinName = parser.identifier("table");
        parser.expect("ON");
        Operand left = parser.operand();
        parser.expect("=");
        Operand right = parser.operand();

        tableOrder.push_back(joinName);
        std::vector<WideRow> joined;
        for (const WideRow& existing : rows) {
            for (const ezdb::Record& record : requireTable(db, joinName).selectAll()) {
                WideRow combined = existing;
                for (const auto& [column, value] : record) {
                    combined[joinName + "." + column] = value;
                }
                if (compareValues(operandValue(combined, left), "=",
                                  operandValue(combined, right))) {
                    joined.push_back(combined);
                }
            }
        }
        rows = std::move(joined);
    }

    // WHERE — keep only matching rows.
    if (parser.accept("WHERE")) {
        std::vector<Condition> conditions = parser.whereClause();
        std::vector<WideRow> kept;
        for (const WideRow& row : rows) {
            if (matchesConditions(row, conditions)) kept.push_back(row);
        }
        rows = std::move(kept);
    }

    // ORDER BY column [ASC|DESC]
    if (parser.accept("ORDER")) {
        parser.expect("BY");
        std::string orderColumn = parser.identifier("column");
        bool descending = parser.accept("DESC");
        if (!descending) parser.accept("ASC");
        std::stable_sort(rows.begin(), rows.end(),
            [&](const WideRow& a, const WideRow& b) {
                const std::string va = resolveColumn(a, orderColumn);
                const std::string vb = resolveColumn(b, orderColumn);
                bool less = compareValues(va, "<", vb);
                return descending ? !less && va != vb : less;
            });
    }

    // LIMIT n
    if (parser.accept("LIMIT")) {
        size_t limit = std::stoul(parser.next().text);
        if (rows.size() > limit) rows.resize(limit);
    }

    if (!parser.atEnd()) throw std::runtime_error("Unexpected text after the query: '" + parser.peek().text + "'.");

    // "*" expands to every column of every table, in order.
    if (selectAll) {
        for (const std::string& tableName : tableOrder) {
            for (const std::string& column : requireTable(db, tableName).columns()) {
                requested.push_back(tableOrder.size() > 1 ? tableName + "." + column : column);
            }
        }
    }

    QueryResult result;
    result.columns = requested;
    for (const WideRow& row : rows) {
        std::vector<std::string> outputRow;
        for (const std::string& column : requested) {
            outputRow.push_back(resolveColumn(row, column));
        }
        result.rows.push_back(outputRow);
    }
    result.message = std::to_string(result.rows.size()) + " row(s)";
    return result;
}

// ---------------------------- INSERT ----------------------------
inline QueryResult runInsert(ezdb::Database& db, Parser& parser) {
    parser.expect("INTO");
    ezdb::Table& table = requireTable(db, parser.identifier("table"));

    parser.expect("(");
    std::vector<std::string> columns;
    do { columns.push_back(parser.identifier("column")); } while (parser.accept(","));
    parser.expect(")");

    parser.expect("VALUES");
    parser.expect("(");
    std::vector<std::string> values;
    do { values.push_back(parser.next().text); } while (parser.accept(","));
    parser.expect(")");

    if (columns.size() != values.size()) {
        throw std::runtime_error("You listed " + std::to_string(columns.size()) +
                                 " column(s) but " + std::to_string(values.size()) + " value(s).");
    }
    ezdb::Record record;
    for (size_t i = 0; i < columns.size(); ++i) record[columns[i]] = values[i];

    std::string integrityError = db.checkForeignKeys(table, record);
    if (!integrityError.empty()) throw std::runtime_error(integrityError);

    long id = table.insert(record);
    QueryResult result;
    result.message = "1 row inserted with id " + std::to_string(id) + ".";
    return result;
}

// ---------------------------- UPDATE ----------------------------
inline QueryResult runUpdate(ezdb::Database& db, Parser& parser) {
    ezdb::Table& table = requireTable(db, parser.identifier("table"));

    parser.expect("SET");
    ezdb::Record newValues;
    do {
        std::string column = parser.identifier("column");
        parser.expect("=");
        newValues[column] = parser.next().text;
    } while (parser.accept(","));

    std::vector<Condition> conditions;
    if (parser.accept("WHERE")) conditions = parser.whereClause();

    // Find the matching ids first, then check and apply the update on each
    // one individually (a one-to-one column must exclude its own record).
    std::vector<long> ids;
    for (const WideRow& row : tableToWideRows(table)) {
        if (matchesConditions(row, conditions)) {
            ids.push_back(std::stol(row.at(table.name() + ".id")));
        }
    }
    for (long id : ids) {
        std::string integrityError = db.checkForeignKeys(table, newValues, id);
        if (!integrityError.empty()) throw std::runtime_error(integrityError);
    }
    for (long id : ids) table.update(id, newValues);

    QueryResult result;
    result.message = std::to_string(ids.size()) + " row(s) updated.";
    return result;
}

// ---------------------------- DELETE ----------------------------
inline QueryResult runDelete(ezdb::Database& db, Parser& parser) {
    parser.expect("FROM");
    ezdb::Table& table = requireTable(db, parser.identifier("table"));

    std::vector<Condition> conditions;
    if (parser.accept("WHERE")) conditions = parser.whereClause();

    std::vector<long> ids;
    for (const WideRow& row : tableToWideRows(table)) {
        if (matchesConditions(row, conditions)) {
            ids.push_back(std::stol(row.at(table.name() + ".id")));
        }
    }
    // Referential integrity: refuse if ANY of them is still referenced.
    for (long id : ids) {
        std::string integrityError = db.checkRecordNotReferenced(table.name(), id);
        if (!integrityError.empty()) throw std::runtime_error(integrityError);
    }
    for (long id : ids) table.remove(id);

    QueryResult result;
    result.message = std::to_string(ids.size()) + " row(s) deleted.";
    return result;
}

// ---------------------------- CREATE TABLE ----------------------------
inline QueryResult runCreate(ezdb::Database& db, Parser& parser) {
    parser.expect("TABLE");
    std::string name = parser.identifier("table");

    parser.expect("(");
    std::vector<std::string> columns;
    std::vector<ezdb::ForeignKey> foreignKeys;
    do {
        std::string column = parser.identifier("column");
        if (column == "id") throw std::runtime_error("The 'id' column is added automatically.");
        columns.push_back(column);
        if (parser.accept("REFERENCES")) {
            std::string target = parser.identifier("table");
            if (!db.getTable(target)) {
                throw std::runtime_error("Cannot reference table '" + target + "': it does not exist.");
            }
            bool isUnique = parser.accept("UNIQUE");
            foreignKeys.push_back({column, target, isUnique});
        }
    } while (parser.accept(","));
    parser.expect(")");

    if (!db.createTable(name, columns, foreignKeys)) {
        throw std::runtime_error("A table named '" + name + "' already exists.");
    }
    QueryResult result;
    result.message = "Table '" + name + "' created.";
    return result;
}

// ---------------------------- DROP TABLE ----------------------------
inline QueryResult runDrop(ezdb::Database& db, Parser& parser) {
    parser.expect("TABLE");
    std::string name = parser.identifier("table");

    std::string integrityError = db.checkTableNotReferenced(name);
    if (!integrityError.empty()) throw std::runtime_error(integrityError);

    if (!db.dropTable(name)) throw std::runtime_error("Table '" + name + "' does not exist.");
    QueryResult result;
    result.message = "Table '" + name + "' deleted.";
    return result;
}

} // namespace detail

// ---------------------------------------------------------------------------
// The one public function: run any query and get the result.
// ---------------------------------------------------------------------------
inline QueryResult execute(ezdb::Database& db, const std::string& sql) {
    try {
        detail::Parser parser(detail::tokenize(sql));
        if (parser.accept("SELECT")) return detail::runSelect(db, parser);
        if (parser.accept("INSERT")) return detail::runInsert(db, parser);
        if (parser.accept("UPDATE")) return detail::runUpdate(db, parser);
        if (parser.accept("DELETE")) return detail::runDelete(db, parser);
        if (parser.accept("CREATE")) return detail::runCreate(db, parser);
        if (parser.accept("DROP"))   return detail::runDrop(db, parser);
        throw std::runtime_error(
            "Unknown command. Use SELECT, INSERT, UPDATE, DELETE, CREATE TABLE or DROP TABLE.");
    } catch (const std::exception& e) {
        QueryResult result;
        result.ok = false;
        result.error = e.what();
        return result;
    }
}

} // namespace ezsql
