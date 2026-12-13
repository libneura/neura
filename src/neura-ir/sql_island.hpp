#pragma once

#include "parser/syntax.hpp"

#include <map>
#include <string>
#include <vector>

namespace neura {

struct SqlColumn {
    std::string name;
    std::string type;
    bool nullable{};
    Span span;
    bool has_default{};
    std::size_t projected_parameter{}; // 1-based, for SELECT {value} [AS name].
};

struct SqlQuery {
    std::string pool;
    std::string digest;
    bool writes{};
    std::vector<SqlColumn> columns;
    std::vector<SqlColumn> parameters; // In hole order.
};

// Cached for one lowering, so two queries see the same snapshot.
struct SqlCatalog {
    struct Schema {
        std::string digest;
        std::map<std::string, std::vector<SqlColumn>> tables;
        bool sqlite{};
    };
    struct Project {
        std::map<std::string, std::pair<std::string, bool>> pools;
        std::map<std::string, Schema> schemas;
    };
    std::map<std::string, Project> projects;
    // Set for a project build: the manifest is <root>/neura.toml.
    std::string project_root;
    SqlQuery check(const SqlSyntax& syntax, std::string pool);
};

} // namespace neura
