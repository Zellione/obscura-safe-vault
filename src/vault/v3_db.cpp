#include "vault/v3_db.h"
#include "vault/tag_bundles.h"

#include "crypto/random.h"
#include "vault/v3_fs.h"
#include "vault/v3_schema.h"
#include "vault/v3_sqlcipher_key.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <format>
#include <limits>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace vault::v3 {
using enum DbStatus;
namespace {

struct MetadataFault {
    int code = 0;
    int count = 0;
    bool at_commit = false;
};

MetadataFault& metadata_fault() noexcept
{
    static thread_local MetadataFault fault;
    return fault;
}

class Statement {
public:
    Statement(sqlite3* db, const char* sql) noexcept
    {
        if (sqlite3_prepare_v2(db, sql, -1, &value_, nullptr) != SQLITE_OK) value_ = nullptr;
    }
    ~Statement()
    {
        sqlite3_finalize(value_);
    }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    [[nodiscard]] sqlite3_stmt* get() const noexcept
    {
        return value_;
    }

private:
    sqlite3_stmt* value_ = nullptr;
};

DbStatus map_status(int code) noexcept
{
    if (code == SQLITE_IOERR_CORRUPTFS) return WrongKeyOrCorrupt;
    switch (code & 0xff) {
    case SQLITE_OK:
    case SQLITE_DONE:
        return Ok;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return Busy;
    case SQLITE_FULL:
        return DiskFull;
    case SQLITE_CONSTRAINT:
        return Constraint;
    case SQLITE_NOTADB:
    case SQLITE_CORRUPT:
        return WrongKeyOrCorrupt;
    default:
        return IoError;
    }
}

DbStatus exec(sqlite3* db, std::string_view sql) noexcept
{
    return map_status(sqlite3_exec(db, std::string{sql}.c_str(), nullptr, nullptr, nullptr));
}

// RESTRICT is immediate even for a deferred foreign key. A single unordered
// DELETE can try a parent before its obsolete children (SQLITE_CONSTRAINT_TRIGGER).
// Delete leaves in batches, preserving all constraints and transaction rollback.
DbStatus delete_absent_nodes(sqlite3* db) noexcept
{
    while (true) {
        if (const auto status = exec(
                db, "DELETE FROM nodes WHERE node_id NOT IN (SELECT node_id FROM osv_live_nodes) "
                    "AND NOT EXISTS (SELECT 1 FROM nodes AS child WHERE "
                    "child.parent_id=nodes.node_id)");
            status != Ok)
            return status;
        if (sqlite3_changes(db) == 0) break;
    }
    Statement remaining{
        db,
        "SELECT 1 FROM nodes WHERE node_id NOT IN (SELECT node_id FROM osv_live_nodes) LIMIT 1"};
    if (!remaining.get()) return map_status(sqlite3_extended_errcode(db));
    const int result = sqlite3_step(remaining.get());
    // Cycles or live references must fail closed, never silently keep stale nodes.
    return result == SQLITE_ROW ? Constraint : map_status(result);
}

bool id_valid(const Id& id) noexcept
{
    return std::ranges::any_of(id, [](uint8_t byte) { return byte != 0; });
}

void bind_id(sqlite3_stmt* statement, int index, const Id& id) noexcept
{
    sqlite3_bind_blob(statement, index, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
}

std::string_view column_text(sqlite3_stmt* statement, int column)
{
    const auto* data = reinterpret_cast<const char*>(sqlite3_column_text(statement, column));
    return data ? std::string_view(data,
                                   static_cast<size_t>(sqlite3_column_bytes(statement, column)))
                : std::string_view{};
}

DbStatus insert_node_tag(sqlite3* db, const IndexNode& node, size_t position, int64_t tag_id)
{
    const auto& tag = node.tags[position];
    Statement insert{
        db, "INSERT INTO node_tags(node_id,tag_id,display_name,tag_order,explicit_assignment) "
            "VALUES(?,?,?,?,?)"};
    if (!insert.get()) return IoError;
    bind_id(insert.get(), 1, node.node_id);
    sqlite3_bind_int64(insert.get(), 2, tag_id);
    sqlite3_bind_text(insert.get(), 3, tag.view().data(), static_cast<int>(tag.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_int64(insert.get(), 4, static_cast<int64_t>(position));
    const bool manual = node.tag_bundles.empty() || !node.tag_provenance ||
                        std::ranges::any_of(node.explicit_tags, [&tag](const auto& item) {
                            return tag_ci_equal(item.view(), tag.view());
                        });
    sqlite3_bind_int(insert.get(), 5, manual ? 1 : 0);
    return map_status(sqlite3_step(insert.get()));
}

DbStatus write_bundle_definition(sqlite3* db, const TagBundle& bundle)
{
    Statement insert{db, "INSERT INTO tag_bundles(bundle_id,name) VALUES(?,?)"};
    if (!insert.get()) return IoError;
    bind_id(insert.get(), 1, bundle.id);
    sqlite3_bind_text(insert.get(), 2, bundle.name.view().data(),
                      static_cast<int>(bundle.name.size()), SQLITE_TRANSIENT);
    if (const auto r = map_status(sqlite3_step(insert.get())); r != Ok) return r;
    if (bundle.tags.size() > INDEX_MAX_TAGS) return Constraint;
    for (size_t i = 0; i < bundle.tags.size(); ++i) {
        Statement member{db, "INSERT INTO bundle_tags(bundle_id,tag,position) VALUES(?,?,?)"};
        if (!member.get()) return IoError;
        bind_id(member.get(), 1, bundle.id);
        sqlite3_bind_text(member.get(), 2, bundle.tags[i].view().data(),
                          static_cast<int>(bundle.tags[i].size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(member.get(), 3, static_cast<int64_t>(i));
        if (const auto r = map_status(sqlite3_step(member.get())); r != Ok) return r;
    }
    return Ok;
}

DbStatus read_bundle_members(sqlite3* db, TagBundle& bundle)
{
    Statement members{db, "SELECT tag FROM bundle_tags WHERE bundle_id=? ORDER BY position"};
    if (!members.get()) return IoError;
    bind_id(members.get(), 1, bundle.id);
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(members.get())) == SQLITE_ROW) {
        if (bundle.tags.size() >= INDEX_MAX_TAGS) return Constraint;
        bundle.tags.emplace_back(column_text(members.get(), 0));
    }
    return map_status(step);
}

DbStatus read_node_assignments(sqlite3* db, IndexNode& node)
{
    node.tag_provenance = true;
    Statement manual{
        db, "SELECT COALESCE(nt.display_name,t.display_name) FROM node_tags nt JOIN tags t "
            "USING(tag_id) WHERE node_id=? AND explicit_assignment=1 ORDER BY tag_order,nt.rowid"};
    if (!manual.get()) return IoError;
    bind_id(manual.get(), 1, node.node_id);
    int row = SQLITE_DONE;
    while ((row = sqlite3_step(manual.get())) == SQLITE_ROW) {
        if (node.explicit_tags.size() >= INDEX_MAX_TAGS) return Constraint;
        node.explicit_tags.emplace_back(column_text(manual.get(), 0));
    }
    if (row != SQLITE_DONE) return map_status(row);
    Statement applied{db, "SELECT bundle_id FROM node_bundles WHERE node_id=? ORDER BY position"};
    if (!applied.get()) return IoError;
    bind_id(applied.get(), 1, node.node_id);
    while ((row = sqlite3_step(applied.get())) == SQLITE_ROW) {
        if (node.tag_bundles.size() >= INDEX_MAX_TAGS ||
            sqlite3_column_bytes(applied.get(), 0) != 16)
            return Constraint;
        Id id{};
        std::copy_n(static_cast<const uint8_t*>(sqlite3_column_blob(applied.get(), 0)), 16,
                    id.begin());
        node.tag_bundles.push_back(id);
    }
    return map_status(row);
}

bool verify_bundle_tags(IndexNode& node, const VaultSettings& settings)
{
    const auto stored = node.tags;
    if (!rebuild_bundle_tags(node, settings) || stored.size() != node.tags.size()) return false;
    for (const auto& tag : stored)
        if (std::ranges::none_of(node.tags, [&tag](const auto& item) {
                return tag_ci_equal(item.view(), tag.view());
            }))
            return false;
    node.tags = stored;
    return true;
}

template <typename T>
void bind_optional_integer(sqlite3_stmt* statement, int index,
                           const std::optional<T>& value) noexcept
{
    if (value.has_value())
        sqlite3_bind_int64(statement, index, static_cast<sqlite3_int64>(*value));
    else
        sqlite3_bind_null(statement, index);
}

struct NodeMetadata {
    std::optional<int> format;
    std::optional<uint32_t> width;
    std::optional<uint32_t> height;
    std::optional<uint64_t> duration_us;
    std::optional<int> codec;
    std::optional<uint64_t> original_size;
    std::optional<uint8_t> sort_key;
    std::optional<bool> animated;
};

NodeMetadata node_metadata(const IndexNode& node) noexcept
{
    NodeMetadata metadata;
    if (node.is_image()) {
        metadata.format = std::to_underlying(node.meta.format);
        metadata.width = node.meta.width;
        metadata.height = node.meta.height;
        metadata.original_size = node.meta.orig_size;
        metadata.animated = node.meta.animated;
    } else if (node.is_video()) {
        metadata.format = std::to_underlying(node.vmeta.container);
        metadata.width = node.vmeta.width;
        metadata.height = node.vmeta.height;
        metadata.duration_us = node.vmeta.duration_us;
        metadata.codec = std::to_underlying(node.vmeta.codec);
        metadata.original_size = node.vmeta.orig_size;
    } else {
        metadata.sort_key = std::to_underlying(node.sort_key);
    }
    return metadata;
}

constexpr const char* NODE_UPSERT_SQL =
    "INSERT INTO nodes(node_id,parent_id,node_type,display_name,sibling_order,favorite,"
    "created_ts,media_format,width,height,duration_us,codec,original_size,sort_key,animated) "
    "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(node_id) DO UPDATE SET "
    "parent_id=excluded.parent_id,node_type=excluded.node_type,display_name=excluded.display_"
    "name,"
    "sibling_order=excluded.sibling_order,favorite=excluded.favorite,created_ts=excluded."
    "created_ts,"
    "media_format=excluded.media_format,width=excluded.width,height=excluded.height,"
    "duration_us=excluded.duration_us,codec=excluded.codec,original_size=excluded.original_"
    "size,"
    "sort_key=excluded.sort_key,animated=excluded.animated";

class MetadataNodeWriter {
public:
    MetadataNodeWriter(Statement& live, Statement& upsert) noexcept : live_(live), upsert_(upsert)
    {}

    bool store(const IndexNode& node, const Id* parent, uint64_t order) const noexcept
    {
        if (!store_one(node, parent, order)) return false;
        for (size_t i = 0; i < node.children.size(); ++i)
            if (!store(node.children[i], &node.node_id, i)) return false;
        return true;
    }

    bool store_one(const IndexNode& node, const Id* parent, uint64_t order) const noexcept
    {
        return id_valid(node.node_id) && mark_live(node.node_id) &&
               bind_node(node, parent, order) && sqlite3_step(upsert_.get()) == SQLITE_DONE;
    }

private:
    bool mark_live(const Id& id) const noexcept
    {
        sqlite3_reset(live_.get());
        sqlite3_clear_bindings(live_.get());
        bind_id(live_.get(), 1, id);
        return sqlite3_step(live_.get()) == SQLITE_DONE;
    }

    bool bind_node(const IndexNode& node, const Id* parent, uint64_t order) const noexcept
    {
        sqlite3_reset(upsert_.get());
        sqlite3_clear_bindings(upsert_.get());
        bind_identity(node, parent, order);
        bind_metadata(node_metadata(node));
        return true;
    }

    void bind_identity(const IndexNode& node, const Id* parent, uint64_t order) const noexcept
    {
        bind_id(upsert_.get(), 1, node.node_id);
        if (parent)
            bind_id(upsert_.get(), 2, *parent);
        else
            sqlite3_bind_null(upsert_.get(), 2);
        sqlite3_bind_int(upsert_.get(), 3, static_cast<int>(std::to_underlying(node.type)));
        const std::string_view display = parent ? node.name.view() : std::string_view{"/"};
        sqlite3_bind_text(upsert_.get(), 4, display.data(), static_cast<int>(display.size()),
                          SQLITE_TRANSIENT);
        sqlite3_bind_int64(upsert_.get(), 5, static_cast<sqlite3_int64>(order));
        sqlite3_bind_int(upsert_.get(), 6, node.favorite ? 1 : 0);
        const uint64_t created = node.is_video() ? node.vmeta.created_ts : node.meta.created_ts;
        sqlite3_bind_int64(upsert_.get(), 7, static_cast<sqlite3_int64>(created));
    }

    void bind_metadata(const NodeMetadata& metadata) const noexcept
    {
        bind_optional_integer(upsert_.get(), 8, metadata.format);
        bind_optional_integer(upsert_.get(), 9, metadata.width);
        bind_optional_integer(upsert_.get(), 10, metadata.height);
        bind_optional_integer(upsert_.get(), 11, metadata.duration_us);
        bind_optional_integer(upsert_.get(), 12, metadata.codec);
        bind_optional_integer(upsert_.get(), 13, metadata.original_size);
        bind_optional_integer(upsert_.get(), 14, metadata.sort_key);
        bind_optional_integer(upsert_.get(), 15, metadata.animated);
    }

    Statement& live_;
    Statement& upsert_;
};

DbStatus store_conversion_entry(Database& database, sqlite3* handle,
                                const MetadataNodeWriter& writer,
                                const ConversionEntry& entry) noexcept
{
    if (!entry.node) return InvalidArgument;
    if (!writer.store_one(*entry.node, entry.parent ? &*entry.parent : nullptr, entry.order)) {
        const auto status = map_status(sqlite3_extended_errcode(handle));
        return status == Ok ? InvalidArgument : status;
    }
    const auto prior = database.conversion_node_id(entry.source_id);
    if (prior.status != Ok) return prior.status;
    if (prior.value && *prior.value != entry.node->node_id) return Constraint;
    return database.record_conversion_node({entry.source_id, entry.node->node_id});
}

std::optional<Id> column_id(sqlite3_stmt* statement, int column) noexcept
{
    if (sqlite3_column_type(statement, column) == SQLITE_NULL) return std::nullopt;
    if (sqlite3_column_bytes(statement, column) != static_cast<int>(Id{}.size()))
        return std::nullopt;
    Id id{};
    const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(statement, column));
    if (bytes == nullptr) return std::nullopt;
    std::copy_n(bytes, id.size(), id.begin());
    return id;
}

template <typename T>
std::optional<T> optional_integer(sqlite3_stmt* statement, int column) noexcept
{
    if (sqlite3_column_type(statement, column) == SQLITE_NULL) return std::nullopt;
    const auto value = sqlite3_column_int64(statement, column);
    if (value < 0 || static_cast<uint64_t>(value) > std::numeric_limits<T>::max())
        return std::nullopt;
    return static_cast<T>(value);
}

std::optional<NodeRecord> read_node(sqlite3_stmt* statement)
{
    const auto id = column_id(statement, 0);
    if (!id || !id_valid(*id)) return std::nullopt;
    const int raw_type = sqlite3_column_int(statement, 2);
    const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(statement, 3));
    const int name_size = sqlite3_column_bytes(statement, 3);
    const auto order = sqlite3_column_int64(statement, 4);
    const auto created = sqlite3_column_int64(statement, 6);
    if (raw_type < 0 || raw_type > 2 || name == nullptr || name_size < 1 || order < 0 ||
        created < 0)
        return std::nullopt;
    NodeRecord node;
    node.node_id = *id;
    if (sqlite3_column_type(statement, 1) != SQLITE_NULL) {
        node.parent_id = column_id(statement, 1);
        if (!node.parent_id) return std::nullopt;
    }
    node.type = static_cast<NodeType>(raw_type);
    node.display_name = std::string_view{name, static_cast<size_t>(name_size)};
    node.sibling_order = static_cast<uint64_t>(order);
    node.favorite = sqlite3_column_int(statement, 5) != 0;
    node.created_ts = static_cast<uint64_t>(created);
    node.media_format = optional_integer<int>(statement, 7);
    node.width = optional_integer<uint32_t>(statement, 8);
    node.height = optional_integer<uint32_t>(statement, 9);
    node.duration_us = optional_integer<uint64_t>(statement, 10);
    node.codec = optional_integer<int>(statement, 11);
    node.original_size = optional_integer<uint64_t>(statement, 12);
    node.sort_key = optional_integer<uint8_t>(statement, 13);
    if (sqlite3_column_type(statement, 14) != SQLITE_NULL)
        node.animated = sqlite3_column_int(statement, 14) != 0;
    return node;
}

constexpr const char* NODE_COLUMNS =
    "node_id,parent_id,node_type,display_name,sibling_order,favorite,created_ts,"
    "media_format,width,height,duration_us,codec,original_size,sort_key,animated";
constexpr const char* NODE_COLUMNS_N =
    "n.node_id,n.parent_id,n.node_type,n.display_name,n.sibling_order,n.favorite,n.created_ts,"
    "n.media_format,n.width,n.height,n.duration_us,n.codec,n.original_size,n.sort_key,n.animated";

bool count_below(sqlite3* db, const char* sql, int64_t limit) noexcept
{
    Statement statement{db, sql};
    return statement.get() && sqlite3_step(statement.get()) == SQLITE_ROW &&
           sqlite3_column_int64(statement.get(), 0) < limit;
}

bool parent_depth_allowed(sqlite3* db, const Id& parent_id) noexcept
{
    Statement statement{db, "WITH RECURSIVE ancestors(id,parent_id,depth) AS ("
                            "SELECT node_id,parent_id,0 FROM nodes WHERE node_id=? UNION ALL "
                            "SELECT n.node_id,n.parent_id,a.depth+1 FROM nodes n JOIN ancestors a "
                            "ON n.node_id=a.parent_id WHERE a.depth<128) "
                            "SELECT max(depth) FROM ancestors"};
    if (!statement.get()) return false;
    bind_id(statement.get(), 1, parent_id);
    return sqlite3_step(statement.get()) == SQLITE_ROW &&
           sqlite3_column_type(statement.get(), 0) != SQLITE_NULL &&
           sqlite3_column_int(statement.get(), 0) < 128;
}

DbStatus configure(sqlite3* db, std::span<const uint8_t, crypto::KEY_SIZE> database_key) noexcept
{
    auto keyspec = sqlcipher_raw_keyspec(database_key);
    auto status =
        map_status(sqlite3_key(db, keyspec.data(), static_cast<int>(decltype(keyspec)::size())));
    if (status != Ok) return status;

    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, 5000);
    // Loadable-extension support is omitted from the pinned SQLCipher build,
    // so the enabling API is intentionally not linked into the application.
    if (int ignored = 0;
        sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, &ignored) != SQLITE_OK ||
        sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, &ignored) != SQLITE_OK)
        return IoError;

    sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 2 * 1024 * 1024);
    sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 128 * 1024);
    sqlite3_limit(db, SQLITE_LIMIT_COLUMN, 128);
    sqlite3_limit(db, SQLITE_LIMIT_EXPR_DEPTH, 64);
    sqlite3_limit(db, SQLITE_LIMIT_ATTACHED, 0);

    if (constexpr std::string_view pragmas = "PRAGMA cipher_memory_security=ON;"
                                             "PRAGMA foreign_keys=ON;"
                                             "PRAGMA trusted_schema=OFF;"
                                             "PRAGMA temp_store=MEMORY;"
                                             "PRAGMA journal_mode=DELETE;"
                                             "PRAGMA synchronous=FULL;";
        (status = exec(db, pragmas)) != Ok)
        return status;

    Statement verify{db, "SELECT count(*) FROM sqlite_schema"};
    if (verify.get() == nullptr) return map_status(sqlite3_extended_errcode(db));
    if (sqlite3_step(verify.get()) != SQLITE_ROW) return map_status(sqlite3_extended_errcode(db));
    return Ok;
}

int user_version(sqlite3* db) noexcept
{
    Statement statement{db, "PRAGMA user_version"};
    if (statement.get() == nullptr || sqlite3_step(statement.get()) != SQLITE_ROW) return -1;
    return sqlite3_column_int(statement.get(), 0);
}

// SQLite's table-rebuild migration keeps all encrypted rows in one transaction.
// Foreign keys are restored before the caller can use the connection.
DbStatus migrate_schema_v1(sqlite3* db) noexcept
{
    auto status = exec(db, "PRAGMA foreign_keys=OFF");
    if (status == Ok) status = exec(db, "BEGIN IMMEDIATE");
    for (const std::string_view table : {"vault_meta", "nodes", "tags"}) {
        if (status != Ok) break;
        const auto prefix = std::string("CREATE TABLE ") + std::string(table);
        const auto begin = SCHEMA_SQL.find(prefix);
        const auto end = SCHEMA_SQL.find("\n);", begin) + 3;
        auto definition = std::string(SCHEMA_SQL.substr(begin, end - begin));
        definition.replace(13, table.size(), std::string(table) + "_new");
        status = exec(db, definition);
        std::string select = "*";
        if (table == "vault_meta")
            select = "singleton,3,root_node_id,app_generation,default_sort,tiles_show_tags,"
                     "migrated_index_version,migrated_probe_caps,migrated_thumb_side";
        if (table == "nodes")
            select =
                "node_id,parent_id,node_type,display_name,sibling_order,favorite,created_ts,"
                "media_format,width,height,duration_ms*1000,codec,original_size,sort_key,animated";
        if (status == Ok)
            status = exec(db, "INSERT INTO " + std::string(table) + "_new SELECT " + select +
                                  " FROM " + std::string(table));
        if (status == Ok) status = exec(db, "DROP TABLE " + std::string(table));
        if (status == Ok)
            status = exec(db, "ALTER TABLE " + std::string(table) + "_new RENAME TO " +
                                  std::string(table));
    }
    if (status == Ok)
        status = exec(
            db,
            "CREATE UNIQUE INDEX one_root_node ON nodes((parent_id IS NULL)) WHERE parent_id IS "
            "NULL;"
            "CREATE INDEX nodes_by_parent_order ON nodes(parent_id,sibling_order);"
            "ALTER TABLE node_tags ADD COLUMN display_name TEXT;"
            "ALTER TABLE node_tags ADD COLUMN tag_order INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE tag_descriptions ADD COLUMN display_tag TEXT;"
            "ALTER TABLE tag_descriptions ADD COLUMN description_order INTEGER NOT NULL DEFAULT 0;"
            "ALTER TABLE tag_field_values ADD COLUMN display_tag TEXT;"
            "ALTER TABLE tag_field_values ADD COLUMN display_field TEXT;"
            "ALTER TABLE tag_field_values ADD COLUMN value_order INTEGER NOT NULL DEFAULT 0;"
            "PRAGMA user_version=2");
    if (status == Ok) status = exec(db, "COMMIT");
    if (status != Ok) (void)exec(db, "ROLLBACK");
    const auto restored = exec(db, "PRAGMA foreign_keys=ON");
    return status == Ok ? restored : status;
}

DbStatus migrate_schema_v2(sqlite3* db) noexcept
{
    auto status = exec(db, "BEGIN IMMEDIATE");
    // v1 migration already rebuilt vault_meta using the current definition.
    if (status == Ok) {
        int stored_version = 0;
        {
            Statement version{db, "SELECT schema_version FROM vault_meta"};
            if (!version.get() || sqlite3_step(version.get()) != SQLITE_ROW)
                status = WrongKeyOrCorrupt;
            else
                stored_version = sqlite3_column_int(version.get(), 0);
        }
        if (status == Ok && stored_version == 2) {
            const auto start = SCHEMA_SQL.find("CREATE TABLE vault_meta");
            const auto end = SCHEMA_SQL.find("\n);", start) + 3;
            auto sql = std::string(SCHEMA_SQL.substr(start, end - start));
            sql.replace(13, 10, "vault_meta_new");
            status = exec(db, sql);
            if (status == Ok)
                status = exec(
                    db, "INSERT INTO vault_meta_new SELECT singleton,3,root_node_id,app_generation,"
                        "default_sort,tiles_show_tags,migrated_index_version,migrated_probe_caps,"
                        "migrated_thumb_side FROM vault_meta; DROP TABLE vault_meta;"
                        "ALTER TABLE vault_meta_new RENAME TO vault_meta");
        }
    }
    if (status == Ok)
        status = exec(db, "ALTER TABLE node_tags ADD COLUMN explicit_assignment INTEGER NOT NULL "
                          "DEFAULT 1 CHECK(explicit_assignment IN (0,1))");
    if (status == Ok)
        status = exec(db, SCHEMA_SQL.substr(SCHEMA_SQL.find("CREATE TABLE tag_bundles")));
    if (status == Ok) status = exec(db, "COMMIT");
    if (status != Ok) (void)exec(db, "ROLLBACK");
    return status;
}

void remove_file(const std::filesystem::path& path) noexcept
{
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

DbStatus copy_database(sqlite3* source, sqlite3* target) noexcept
{
    sqlite3_backup* backup = sqlite3_backup_init(target, "main", source, "main");
    if (!backup) return map_status(sqlite3_extended_errcode(target));
    int step = SQLITE_OK;
    do {
        step = sqlite3_backup_step(backup, 128);
        if (step == SQLITE_BUSY || step == SQLITE_LOCKED) sqlite3_sleep(10);
    } while (step == SQLITE_OK || step == SQLITE_BUSY || step == SQLITE_LOCKED);
    const int finished = sqlite3_backup_finish(backup);
    return map_status(step == SQLITE_DONE ? finished : step);
}

bool sync_file(const std::filesystem::path& path) noexcept
{
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    const bool synced = ::fsync(fd) == 0;
    ::close(fd);
    return synced;
}

bool publish_backup(const std::filesystem::path& temporary,
                    const std::filesystem::path& destination,
                    const std::filesystem::path& parent) noexcept
{
    if (!sync_file(temporary) || ::link(temporary.c_str(), destination.c_str()) != 0) return false;
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        remove_file(destination);
        return false;
    }
    const bool published = ::fsync(directory) == 0;
    if (published) ::unlink(temporary.c_str());
    const bool cleaned = published && ::fsync(directory) == 0;
    ::close(directory);
    if (!cleaned) remove_file(destination);
    return cleaned;
}

}  // namespace

Database::~Database()
{
    if (handle_ != nullptr) sqlite3_close(handle_);
}

Database::Database(Database&& other) noexcept
    : commit_diagnostic_(other.commit_diagnostic_), handle_(std::exchange(other.handle_, nullptr))
{}

Database& Database::operator=(Database&& other) noexcept
{
    if (this != &other) {
        if (handle_ != nullptr) sqlite3_close(handle_);
        commit_diagnostic_ = other.commit_diagnostic_;
        handle_ = std::exchange(other.handle_, nullptr);
    }
    return *this;
}

Database::OpenResult Database::open_raw(const std::filesystem::path& path,
                                        std::span<const uint8_t, crypto::KEY_SIZE> key,
                                        int flags) noexcept
{
    sqlite3* raw = nullptr;
    if (const int opened =
            sqlite3_open_v2(path.c_str(), &raw, flags | SQLITE_OPEN_FULLMUTEX, nullptr);
        opened != SQLITE_OK) {
        const auto status = map_status(opened);
        sqlite3_close(raw);
        return {status, std::nullopt};
    }
    Database db{raw};
    if (const auto status = configure(raw, key); status != Ok) return {status, std::nullopt};
    return {Ok, std::move(db)};
}

Database::OpenResult Database::create(const std::filesystem::path& path,
                                      std::span<const uint8_t, crypto::KEY_SIZE> database_key,
                                      const Id& root_node_id) noexcept
{
    if (!id_valid(root_node_id)) return {InvalidArgument, std::nullopt};
    const int claimed = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (claimed < 0) return {IoError, std::nullopt};
    ::close(claimed);
    auto result = open_raw(path, database_key, SQLITE_OPEN_READWRITE);
    if (!result.database) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return result;
    }
    auto* db = result.database->handle_;
    if (exec(db, "BEGIN IMMEDIATE") != Ok || exec(db, SCHEMA_SQL) != Ok) {
        exec(db, "ROLLBACK");
        const auto status = map_status(sqlite3_extended_errcode(db));
        result.database.reset();
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return {status, std::nullopt};
    }
    Statement meta{db,
                   "INSERT INTO vault_meta(singleton,schema_version,root_node_id) VALUES(1,3,?)"};
    if (Statement root{
            db,
            "INSERT INTO nodes(node_id,parent_id,node_type,display_name,sibling_order,sort_key) "
            "VALUES(?,NULL,0,'/',0,7)"};
        !meta.get() || !root.get() ||
        sqlite3_bind_blob(meta.get(), 1, root_node_id.data(), static_cast<int>(root_node_id.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_blob(root.get(), 1, root_node_id.data(), static_cast<int>(root_node_id.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_step(meta.get()) != SQLITE_DONE || sqlite3_step(root.get()) != SQLITE_DONE ||
        exec(db, "COMMIT") != Ok) {
        const auto status = map_status(sqlite3_extended_errcode(db));
        exec(db, "ROLLBACK");
        result.database.reset();
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return {status, std::nullopt};
    }
    return result;
}

Database::OpenResult
Database::create_in_root(const VaultRoot& root,
                         std::span<const uint8_t, crypto::KEY_SIZE> database_key,
                         const Id& root_node_id) noexcept
{
    if (!id_valid(root_node_id)) return {InvalidArgument, std::nullopt};
    const int fd =
        ::openat(root.native_handle(), "vault.db", O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (struct stat st{}; fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                          st.st_size != 0 || st.st_nlink != 1 || (st.st_mode & 0777) != 0600 ||
                          st.st_uid != ::geteuid()) {
        if (fd >= 0) ::close(fd);
        return {IoError, std::nullopt};
    }
    const std::filesystem::path pinned =
        std::filesystem::path{"/proc/self/fd"} / std::to_string(fd);
    auto result = open_raw(pinned, database_key, SQLITE_OPEN_READWRITE);
    ::close(fd);
    if (!result.database) return result;
    auto* db = result.database->handle_;
    if (exec(db, "BEGIN IMMEDIATE") != Ok || exec(db, SCHEMA_SQL) != Ok) {
        exec(db, "ROLLBACK");
        return {map_status(sqlite3_extended_errcode(db)), std::nullopt};
    }
    Statement meta{db,
                   "INSERT INTO vault_meta(singleton,schema_version,root_node_id) VALUES(1,3,?)"};
    if (Statement root_row{
            db,
            "INSERT INTO nodes(node_id,parent_id,node_type,display_name,sibling_order,sort_key) "
            "VALUES(?,NULL,0,'/',0,7)"};
        !meta.get() || !root_row.get() ||
        sqlite3_bind_blob(meta.get(), 1, root_node_id.data(), static_cast<int>(root_node_id.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_blob(root_row.get(), 1, root_node_id.data(),
                          static_cast<int>(root_node_id.size()), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_step(meta.get()) != SQLITE_DONE || sqlite3_step(root_row.get()) != SQLITE_DONE ||
        exec(db, "COMMIT") != Ok) {
        const auto status = map_status(sqlite3_extended_errcode(db));
        exec(db, "ROLLBACK");
        return {status, std::nullopt};
    }
    return result;
}

Database::OpenResult Database::open(const std::filesystem::path& path,
                                    std::span<const uint8_t, crypto::KEY_SIZE> database_key,
                                    bool writable) noexcept
{
    auto result =
        open_raw(path, database_key, writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY);
    if (!result.database) return result;
    const int version = user_version(result.database->handle_);
    if (version < 0) return {WrongKeyOrCorrupt, std::nullopt};
    if (version > SCHEMA_VERSION) return {UnsupportedVersion, std::nullopt};
    if (version < SCHEMA_VERSION) {
        if (version != 1 && version != 2) return {UnsupportedVersion, std::nullopt};
        if (!writable) {
            // Older backups remain immutable: upgrade a private in-memory
            // SQLCipher copy for inspection/restore, never the source snapshot.
            auto memory =
                open_raw(":memory:", database_key, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
            if (!memory.database) return memory;
            if (const auto copied =
                    copy_database(result.database->handle_, memory.database->handle_);
                copied != Ok)
                return {copied, std::nullopt};
            result = std::move(memory);
        }
        if (version == 1) {
            if (const auto migrated = migrate_schema_v1(result.database->handle_); migrated != Ok)
                return {migrated, std::nullopt};
        }
        if (const auto migrated = migrate_schema_v2(result.database->handle_); migrated != Ok)
            return {migrated, std::nullopt};
    }
    if (!database_healthy(*result.database)) return {WrongKeyOrCorrupt, std::nullopt};
    return result;
}

Database::OpenResult
Database::open_read_only(const VaultRoot& root,
                         std::span<const uint8_t, crypto::KEY_SIZE> database_key) noexcept
{
    const int fd =
        ::openat(root.native_handle(), "vault.db", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (struct stat st{}; fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                          st.st_nlink != 1 || (st.st_mode & 0777) != 0600 ||
                          st.st_uid != ::geteuid()) {
        if (fd >= 0) ::close(fd);
        return {IoError, std::nullopt};
    }
    const std::filesystem::path pinned =
        std::filesystem::path{"/proc/self/fd"} / std::to_string(fd);
    auto result = open(pinned, database_key, false);
    ::close(fd);
    return result;
}

Database::OpenResult
Database::open_writable(const VaultRoot& root,
                        std::span<const uint8_t, crypto::KEY_SIZE> database_key) noexcept
{
    const int fd =
        ::openat(root.native_handle(), "vault.db", O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (struct stat st{}; fd < 0 || ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
                          st.st_nlink != 1 || (st.st_mode & 0777) != 0600 ||
                          st.st_uid != ::geteuid()) {
        if (fd >= 0) ::close(fd);
        return {IoError, std::nullopt};
    }
    const std::filesystem::path pinned =
        std::filesystem::path{"/proc/self/fd"} / std::to_string(fd);
    auto result = open(pinned, database_key, true);
    ::close(fd);
    return result;
}

bool database_healthy(const Database& database) noexcept
{
    if (!database.handle_) return false;
    Statement statement{database.handle_, "PRAGMA quick_check"};
    if (!statement.get() || sqlite3_step(statement.get()) != SQLITE_ROW) return false;
    const auto* text = sqlite3_column_text(statement.get(), 0);
    return text != nullptr && std::string_view{reinterpret_cast<const char*>(text)} == "ok";
}

bool database_deep_healthy(const Database& database) noexcept
{
    if (!database.handle_) return false;
    Statement integrity{database.handle_, "PRAGMA integrity_check"};
    if (!integrity.get() || sqlite3_step(integrity.get()) != SQLITE_ROW) return false;
    if (const auto* text = sqlite3_column_text(integrity.get(), 0);
        !text || std::string_view{reinterpret_cast<const char*>(text)} != "ok")
        return false;
    Statement foreign_keys{database.handle_, "PRAGMA foreign_key_check"};
    return foreign_keys.get() && sqlite3_step(foreign_keys.get()) == SQLITE_DONE;
}

DbStatus maintain_database(Database& database) noexcept
{
    if (!database.handle_) return InvalidArgument;
    if (auto status = exec(database.handle_, "PRAGMA optimize"); status != Ok) return status;
    // VACUUM implements its rewrite through SQLite's private `vacuum_db` attachment.
    // Normal vault queries forbid all attachments; open one slot only for this statement and
    // restore the hardening limit before returning, including on failure.
    const int old_limit = sqlite3_limit(database.handle_, SQLITE_LIMIT_ATTACHED, 1);
    const auto vacuum = exec(database.handle_, "VACUUM");
    (void)sqlite3_limit(database.handle_, SQLITE_LIMIT_ATTACHED, old_limit);
    if (vacuum != Ok) return vacuum;
    return database_deep_healthy(database) ? Ok : WrongKeyOrCorrupt;
}

Id database_root_node_id(const Database& database) noexcept
{
    Id result{};
    Statement statement{database.handle_, "SELECT root_node_id FROM vault_meta WHERE singleton=1"};
    if (!statement.get() || sqlite3_step(statement.get()) != SQLITE_ROW ||
        sqlite3_column_bytes(statement.get(), 0) != static_cast<int>(result.size()))
        return {};
    if (const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(statement.get(), 0));
        bytes)
        std::copy_n(bytes, result.size(), result.begin());
    return result;
}

DbStatus Database::insert_node(const NodeRecord& node) noexcept
{
    if (!handle_ || !id_valid(node.node_id) || !node.parent_id || !id_valid(*node.parent_id) ||
        node.display_name.empty() || node.display_name.size() > 255 ||
        node.sibling_order > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        node.created_ts > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        return InvalidArgument;
    if (!parent_depth_allowed(handle_, *node.parent_id)) return Constraint;
    Statement statement{handle_,
                        "INSERT INTO "
                        "nodes(node_id,parent_id,node_type,display_name,sibling_order,favorite,"
                        "created_ts,media_format,width,height,duration_us,codec,original_size,sort_"
                        "key,animated) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    bind_id(statement.get(), 1, node.node_id);
    bind_id(statement.get(), 2, *node.parent_id);
    sqlite3_bind_int(statement.get(), 3, static_cast<int>(std::to_underlying(node.type)));
    sqlite3_bind_text(statement.get(), 4, node.display_name.view().data(),
                      static_cast<int>(node.display_name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_int64(statement.get(), 5, static_cast<sqlite3_int64>(node.sibling_order));
    sqlite3_bind_int(statement.get(), 6, node.favorite ? 1 : 0);
    sqlite3_bind_int64(statement.get(), 7, static_cast<sqlite3_int64>(node.created_ts));
    const auto bind_optional = [&](int index, const auto& value) {
        if (value)
            sqlite3_bind_int64(statement.get(), index, static_cast<sqlite3_int64>(*value));
        else
            sqlite3_bind_null(statement.get(), index);
    };
    bind_optional(8, node.media_format);
    bind_optional(9, node.width);
    bind_optional(10, node.height);
    bind_optional(11, node.duration_us);
    bind_optional(12, node.codec);
    bind_optional(13, node.original_size);
    bind_optional(14, node.sort_key);
    bind_optional(15, node.animated);
    return map_status(sqlite3_step(statement.get()));
}

DbStatus Database::commit_conversion_batch(std::span<const ConversionEntry> entries,
                                           std::span<const ObjectRecord> objects) noexcept
{
    const auto marker = conversion_marker();
    if (marker.status != Ok) return marker.status;
    if (!marker.value) return InvalidArgument;
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return status;
    auto generation = settings();
    if (generation.status != Ok || generation.value.app_generation >=
                                       static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        (void)exec(handle_, "ROLLBACK");
        return generation.status != Ok ? generation.status : Constraint;
    }
    ++generation.value.app_generation;
    Statement upsert{handle_, NODE_UPSERT_SQL};
    // Keep validation bounded to this batch; never revisit previously copied nodes.
    status = exec(handle_, "CREATE TEMP TABLE IF NOT EXISTS osv_conversion_batch("
                           "node_id BLOB PRIMARY KEY) WITHOUT ROWID");
    if (status == Ok) status = exec(handle_, "DELETE FROM osv_conversion_batch");
    Statement seen{handle_, "INSERT INTO osv_conversion_batch VALUES(?)"};
    if (!upsert.get() || !seen.get()) status = IoError;
    MetadataNodeWriter writer{seen, upsert};
    for (const auto& entry : entries) {
        if (status != Ok) break;
        status = store_conversion_entry(*this, handle_, writer, entry);
    }
    for (const auto& object : objects) {
        if (status != Ok) break;
        auto committed = object;
        committed.creation_generation = generation.value.app_generation;
        status = insert_object(committed);
    }
    if (status == Ok) status = set_settings(generation.value);
    if (status == Ok) status = exec(handle_, "COMMIT");
    if (status != Ok) (void)exec(handle_, "ROLLBACK");
    return status;
}

void inject_metadata_failure_for_test(int code, int count, bool at_commit) noexcept
{
    metadata_fault().code = code;
    metadata_fault().count = count;
    metadata_fault().at_commit = at_commit;
}

std::string commit_error_message(const CommitDiagnostic& diagnostic)
{
    std::string_view reason = "storage I/O failure";
    switch (diagnostic.status) {
    case Ok:
        return {};
    case Busy:
        reason = "database busy/locked";
        break;
    case DiskFull:
        reason = "disk full";
        break;
    case Constraint:
        reason = "metadata constraint rejected";
        break;
    case InvalidArgument:
        reason = "invalid metadata";
        break;
    case WrongKeyOrCorrupt:
        reason = "database authentication/corruption failure";
        break;
    case UnsupportedVersion:
        reason = "unsupported database version";
        break;
    case IoError:
        break;
    }
    return std::format("{} ({}; db={}; os={}; attempts={})", reason, diagnostic.operation,
                       diagnostic.sqlite_code, diagnostic.system_code, diagnostic.attempts);
}

DbStatus Database::sync_metadata(const IndexNode& root, const VaultSettings& settings,
                                 std::span<const SavedSearch> searches,
                                 std::span<const ObjectRecord> objects) noexcept
{
    // Bound UI blocking: three transaction attempts, each with a short SQLite
    // busy wait. Retry only after rollback restored autocommit, never on I/O,
    // corruption, full disks, or invalid user metadata.
    if (commit_diagnostic_.status != Ok && !commit_diagnostic_.retry_safe)
        return commit_diagnostic_.status;
    if (handle_) sqlite3_busy_timeout(handle_, 100);
    for (int attempt = 1; attempt <= 3; ++attempt) {
        commit_diagnostic_ = {};
        const auto status = sync_metadata_once(root, settings, searches, objects);
        commit_diagnostic_.attempts = attempt;
        if (status != Busy || !commit_diagnostic_.retry_safe || attempt == 3) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25 * attempt));
    }
    if (handle_) sqlite3_busy_timeout(handle_, 5000);
    return commit_diagnostic_.status;
}

DbStatus Database::sync_metadata_once(const IndexNode& root,          // NOSONAR cpp:S3776
                                      const VaultSettings& settings,  // NOSONAR cpp:S3776
                                      std::span<const SavedSearch> searches,
                                      std::span<const ObjectRecord> staged_objects) noexcept
{
    const char* operation = "begin";
    const auto failure = [&](DbStatus status, int injected = 0) {
        // Capture before ROLLBACK/statement cleanup overwrites SQLite's error.
        const int database_code = handle_ ? sqlite3_extended_errcode(handle_) : 0;
        const int code = injected ? injected : database_code;
        commit_diagnostic_ = {status,
                              operation,
                              code == SQLITE_OK || code == SQLITE_DONE || code == SQLITE_ROW ? 0
                                                                                             : code,
                              (handle_ && !injected && (status == IoError || status == DiskFull))
                                  ? sqlite3_system_errno(handle_)
                                  : 0,
                              0,
                              false};
        bool restored = handle_ != nullptr;
        if (handle_ && !sqlite3_get_autocommit(handle_)) restored = exec(handle_, "ROLLBACK") == Ok;
        commit_diagnostic_.retry_safe = restored && sqlite3_get_autocommit(handle_) &&
                                        status != WrongKeyOrCorrupt && status != UnsupportedVersion;
        return status;
    };
    if (!handle_ || !id_valid(root.node_id) || !root.is_gallery()) return failure(InvalidArgument);
    if (metadata_fault().count > 0 && !metadata_fault().at_commit) {
        --metadata_fault().count;
        return failure(map_status(metadata_fault().code), metadata_fault().code);
    }
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return failure(status);
    const auto prior_settings = this->settings();
    if (prior_settings.status != Ok) {
        return failure(prior_settings.status);
    }
    const uint64_t next_generation = prior_settings.value.app_generation + 1;
    operation = "nodes";
    status = exec(handle_, "CREATE TEMP TABLE IF NOT EXISTS osv_live_nodes("
                           "node_id BLOB PRIMARY KEY CHECK(length(node_id)=16)) WITHOUT ROWID");
    if (status == Ok) status = exec(handle_, "DELETE FROM osv_live_nodes");
    // Free the persisted sibling-order namespace before applying a potentially
    // arbitrary reorder; the unique(parent_id,sibling_order) constraint remains active.
    if (status == Ok)
        status = exec(handle_, "UPDATE nodes SET sibling_order=sibling_order+2000000");

    if (status != Ok) return failure(status);
    // Free the sibling-name namespace in the same transaction, too. BLOB
    // node IDs compare distinctly from every TEXT display name, including
    // hostile text containing NUL. They are unique, meet the byte-length
    // constraint, and are replaced by the complete tree before COMMIT. Never
    // commit these placeholders, or accept pre-existing non-text names.
    if (status == Ok) {
        Statement non_text{handle_,
                           "SELECT 1 FROM nodes WHERE typeof(display_name)!='text' LIMIT 1"};
        if (!non_text.get() || sqlite3_step(non_text.get()) != SQLITE_DONE)
            status = InvalidArgument;
    }
    if (status == Ok) status = exec(handle_, "UPDATE nodes SET display_name=node_id");

    if (status != Ok) return failure(status);
    Statement live{handle_, "INSERT INTO osv_live_nodes(node_id) VALUES(?)"};
    if (!live.get()) return failure(map_status(sqlite3_extended_errcode(handle_)));
    Statement upsert{handle_, NODE_UPSERT_SQL};
    if (!upsert.get()) return failure(map_status(sqlite3_extended_errcode(handle_)));
    if (MetadataNodeWriter node_writer{live, upsert};
        status == Ok && !node_writer.store(root, nullptr, 0)) {
        status = map_status(sqlite3_extended_errcode(handle_));
        // Validation can fail before SQLite is called. Its previous successful
        // step must never turn a partial live-node set into a committed deletion.
        if (status == Ok) status = InvalidArgument;
    }
    if (status == Ok)
        status =
            exec(handle_,
                 "DELETE FROM objects WHERE node_id NOT IN (SELECT node_id FROM osv_live_nodes)");
    if (status == Ok) {
        operation = "remove nodes";
        status = delete_absent_nodes(handle_);
    }
    if (status == Ok) operation = "objects";
    if (status != Ok) return failure(status);
    Statement staged_owner_is_live{handle_, "SELECT 1 FROM osv_live_nodes WHERE node_id=?"};
    if (status == Ok && !staged_owner_is_live.get())
        status = map_status(sqlite3_extended_errcode(handle_));
    for (const auto& object : staged_objects) {  // NOSONAR cpp:S924 -- fail-fast transaction loop
        if (status != Ok) break;
        sqlite3_reset(staged_owner_is_live.get());
        sqlite3_clear_bindings(staged_owner_is_live.get());
        bind_id(staged_owner_is_live.get(), 1, object.node_id);
        const int owner_result = sqlite3_step(staged_owner_is_live.get());
        if (owner_result == SQLITE_DONE) continue;
        if (owner_result != SQLITE_ROW) return failure(map_status(owner_result));
        Statement erase{handle_, "DELETE FROM objects WHERE node_id=? AND role=?"};
        if (!erase.get()) {
            status = map_status(sqlite3_extended_errcode(handle_));
            break;
        }
        bind_id(erase.get(), 1, object.node_id);
        sqlite3_bind_int(erase.get(), 2, static_cast<int>(std::to_underlying(object.role)));
        status = map_status(sqlite3_step(erase.get()));
        if (status != Ok) return failure(status);
        ObjectRecord committed = object;
        committed.creation_generation = next_generation;
        status = insert_object(committed);
        if (status != Ok) return failure(status);
    }

    if (status != Ok) return failure(status);
    operation = "tags";
    // Rebuild the bounded metadata joins inside the same transaction. Object
    // rows are deliberately untouched for every live node.
    for (const char* sql :
         {"DELETE FROM node_bundles", "DELETE FROM bundle_tags", "DELETE FROM tag_bundles",
          "DELETE FROM node_tags", "DELETE FROM tag_field_values", "DELETE FROM tag_descriptions",
          "DELETE FROM category_fields", "DELETE FROM tag_categories", "DELETE FROM tags",
          "DELETE FROM saved_searches"})
        if (status == Ok) status = exec(handle_, sql);

    if (status != Ok) return failure(status);
    const auto ci_equal = [](std::string_view a, std::string_view b) {
        return a.size() == b.size() &&
               std::ranges::equal(a, b, [](unsigned char x, unsigned char y) {
                   const auto fold = [](unsigned char c) {
                       return c >= 'A' && c <= 'Z' ? c + 32 : c;
                   };
                   return fold(x) == fold(y);
               });
    };
    std::vector<crypto::SecureString> tags;
    const auto register_tag = [&](std::string_view display) {
        if (std::ranges::none_of(tags,
                                 [&](const auto& item) { return ci_equal(item.view(), display); }))
            tags.emplace_back(display);
    };
    std::function<void(const IndexNode&)> gather_tags = [&](const IndexNode& node) {
        if (status != Ok) return;
        if (node.tags.size() > INDEX_MAX_TAGS) {
            status = Constraint;
            return;
        }
        for (const auto& tag : node.tags)
            register_tag(tag.view());
        for (const auto& child : node.children)
            gather_tags(child);
    };
    gather_tags(root);
    for (const auto& item : settings.tag_descriptions)
        register_tag(item.tag.view());
    for (const auto& item : settings.tag_field_values)
        register_tag(item.tag.view());
    if (status != Ok) return failure(status);
    for (size_t i = 0; i < tags.size() && status == Ok; ++i)  // NOSONAR cpp:S886
        status = add_tag(static_cast<int64_t>(i + 1), tags[i].view(), tags[i].view());
    if (status != Ok) return failure(status);
    const auto tag_id = [&](std::string_view value) {  // NOSONAR cpp:S3574
        const auto it = std::ranges::find_if(
            tags, [&](const auto& tag) { return ci_equal(tag.view(), value); });
        return it == tags.end() ? 0 : static_cast<int64_t>(std::distance(tags.begin(), it) + 1);
    };
    std::function<void(const IndexNode&)> assign_tags = [&](const IndexNode& node) {
        for (size_t i = 0; i < node.tags.size() && status == Ok; ++i)
            status = insert_node_tag(handle_, node, i, tag_id(node.tags[i].view()));
        for (const auto& child : node.children)
            assign_tags(child);
    };
    assign_tags(root);
    if (status != Ok) return failure(status);
    operation = "tag bundles";
    status = write_bundles(root, settings);
    if (status != Ok) return failure(status);
    operation = "categories";
    for (size_t i = 0; i < settings.categories.size() && status == Ok; ++i) {
        const auto& category = settings.categories[i];
        Statement insert{
            handle_, "INSERT INTO tag_categories(category_id,display_name,swatch) VALUES(?,?,?)"};
        if (!insert.get()) {
            status = map_status(sqlite3_extended_errcode(handle_));
            break;
        }
        const auto category_id = static_cast<int64_t>(i + 1);
        sqlite3_bind_int64(insert.get(), 1, category_id);
        sqlite3_bind_text(insert.get(), 2, category.name.view().data(),
                          static_cast<int>(category.name.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(insert.get(), 3, category.swatch);
        status = map_status(sqlite3_step(insert.get()));
        for (size_t field_index = 0; field_index < category.fields.size() && status == Ok;
             ++field_index) {
            Statement field{handle_,
                            "INSERT INTO category_fields(category_id,field_order,display_name) "
                            "VALUES(?,?,?)"};
            if (!field.get()) {  // NOSONAR cpp:S134 -- bounded category/field hierarchy
                status = map_status(sqlite3_extended_errcode(handle_));
                break;
            }
            sqlite3_bind_int64(field.get(), 1, category_id);
            sqlite3_bind_int64(field.get(), 2, static_cast<sqlite3_int64>(field_index));
            sqlite3_bind_text(field.get(), 3, category.fields[field_index].view().data(),
                              static_cast<int>(category.fields[field_index].size()),
                              SQLITE_TRANSIENT);
            status = map_status(sqlite3_step(field.get()));
        }
    }
    if (status != Ok) return failure(status);
    operation = "tag descriptions";
    for (size_t i = 0; i < settings.tag_descriptions.size() && status == Ok; ++i) {
        const auto& description = settings.tag_descriptions[i];
        status = set_tag_description(tag_id(description.tag.view()), description.text.view());
        if (status != Ok) return failure(status);
        Statement update{
            handle_,
            "UPDATE tag_descriptions SET display_tag=?,description_order=? WHERE tag_id=?"};
        if (!update.get()) {
            status = map_status(sqlite3_extended_errcode(handle_));
            break;
        }
        sqlite3_bind_text(update.get(), 1, description.tag.view().data(),
                          static_cast<int>(description.tag.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(update.get(), 2, static_cast<int64_t>(i));
        sqlite3_bind_int64(update.get(), 3, tag_id(description.tag.view()));
        status = map_status(sqlite3_step(update.get()));
    }
    if (status != Ok) return failure(status);
    operation = "tag fields";
    size_t value_order = 0;
    for (const auto& value : settings.tag_field_values) {  // NOSONAR cpp:S924
        const std::string_view tag = value.tag.view();
        const size_t colon = tag.find(':');
        if (colon == std::string_view::npos) {
            status = Constraint;
            break;
        }
        const std::string_view category_name = tag.substr(0, colon);
        const auto category = std::ranges::find_if(settings.categories, [&](const auto& item) {
            return ci_equal(item.name.view(), category_name);
        });
        if (category == settings.categories.end()) {
            status = Constraint;
            break;
        }
        const auto field = std::ranges::find_if(category->fields, [&](const auto& item) {
            return ci_equal(item.view(), value.field.view());
        });
        if (field == category->fields.end()) {
            status = Constraint;
            break;
        }
        status = set_tag_field_value(
            {tag_id(tag),
             static_cast<int64_t>(std::distance(settings.categories.begin(), category) + 1),
             static_cast<uint32_t>(std::distance(category->fields.begin(), field)), value.value});
        if (status != Ok) break;
        Statement update{handle_,
                         "UPDATE tag_field_values SET display_tag=?,display_field=?,value_order=? "
                         "WHERE tag_id=? AND category_id=? AND field_order=?"};
        if (!update.get()) {
            status = map_status(sqlite3_extended_errcode(handle_));
            break;
        }
        sqlite3_bind_text(update.get(), 1, value.tag.view().data(),
                          static_cast<int>(value.tag.size()), SQLITE_TRANSIENT);
        sqlite3_bind_text(update.get(), 2, value.field.view().data(),
                          static_cast<int>(value.field.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int64(update.get(), 3, static_cast<int64_t>(value_order++));
        sqlite3_bind_int64(update.get(), 4, tag_id(tag));
        sqlite3_bind_int64(
            update.get(), 5,
            static_cast<int64_t>(std::distance(settings.categories.begin(), category) + 1));
        sqlite3_bind_int64(update.get(), 6,
                           static_cast<int64_t>(std::distance(category->fields.begin(), field)));
        status = map_status(sqlite3_step(update.get()));
        if (status != Ok) break;
    }
    if (status != Ok) return failure(status);
    operation = "settings";
    SettingsRecord record;
    record.app_generation = next_generation;
    record.default_sort = std::to_underlying(settings.default_sort);
    record.tiles_show_tags = settings.tiles_show_tags;
    record.migrated_index_version = settings.migrated_index_version;
    record.migrated_probe_caps = settings.migrated_probe_caps;
    record.migrated_thumb_side = settings.migrated_thumb_side;
    status = set_settings(record);
    if (status != Ok) return failure(status);
    operation = "saved searches";
    for (size_t i = 0; i < searches.size() && status == Ok; ++i)  // NOSONAR cpp:S886
        status =
            add_saved_search({static_cast<int64_t>(i + 1), searches[i].name, searches[i].query});
    if (status != Ok) return failure(status);
    operation = "commit";
    if (metadata_fault().count > 0 && metadata_fault().at_commit) {
        --metadata_fault().count;
        return failure(map_status(metadata_fault().code), metadata_fault().code);
    }
    status = exec(handle_, "COMMIT");
    if (status != Ok) return failure(status);
    return Ok;
}

DbResult<std::vector<NodeRecord>> Database::list_children(const Id& parent_id) const noexcept
{
    DbResult<std::vector<NodeRecord>> result{Ok, {}};
    if (!handle_ || !id_valid(parent_id)) return {InvalidArgument, {}};
    const std::string sql = std::string{"SELECT "} + NODE_COLUMNS +
                            " FROM nodes WHERE parent_id=? ORDER BY sibling_order";
    Statement statement{handle_, sql.c_str()};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    bind_id(statement.get(), 1, parent_id);
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        auto node = read_node(statement.get());
        if (!node) return {WrongKeyOrCorrupt, {}};
        result.value.push_back(std::move(*node));
    }
    return result;
}

DbResult<std::optional<NodeRecord>> Database::find_node(const Id& node_id) const noexcept
{
    if (!handle_ || !id_valid(node_id)) return {InvalidArgument, std::nullopt};
    const std::string sql = std::string{"SELECT "} + NODE_COLUMNS + " FROM nodes WHERE node_id=?";
    Statement statement{handle_, sql.c_str()};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), std::nullopt};
    bind_id(statement.get(), 1, node_id);
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE) return {Ok, std::nullopt};
    if (step != SQLITE_ROW) return {map_status(step), std::nullopt};
    auto node = read_node(statement.get());
    if (!node) return {WrongKeyOrCorrupt, std::nullopt};
    return {Ok, std::move(node)};
}

DbResult<std::vector<NodeRecord>> Database::search_nodes(std::string_view term) const noexcept
{
    DbResult<std::vector<NodeRecord>> result{Ok, {}};
    if (!handle_ || term.size() > 255) return {InvalidArgument, {}};
    const std::string sql = std::string{"SELECT DISTINCT "} + NODE_COLUMNS_N +
                            " FROM nodes n LEFT JOIN node_tags nt ON nt.node_id=n.node_id "
                            "LEFT JOIN tags t ON t.tag_id=nt.tag_id "
                            "WHERE n.display_name LIKE '%'||?||'%' COLLATE NOCASE "
                            "OR t.display_name LIKE '%'||?||'%' COLLATE NOCASE "
                            "ORDER BY n.node_id";
    Statement statement{handle_, sql.c_str()};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    sqlite3_bind_text(statement.get(), 1, term.data(), static_cast<int>(term.size()),
                      SQLITE_TRANSIENT);
    sqlite3_bind_text(statement.get(), 2, term.data(), static_cast<int>(term.size()),
                      SQLITE_TRANSIENT);
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        auto node = read_node(statement.get());
        if (!node) return {WrongKeyOrCorrupt, {}};
        result.value.push_back(std::move(*node));
    }
    return result;
}

DbStatus Database::insert_object(const ObjectRecord& object) noexcept
{
    if (!handle_ || !id_valid(object.object_id) || !id_valid(object.node_id) ||
        object.encrypted_length == 0 || object.frame_plain_limit == 0 ||
        object.frame_plain_limit > 1048576 || object.frame_count == 0)
        return InvalidArgument;
    Statement statement{handle_,
                        "INSERT INTO "
                        "objects(object_id,node_id,role,encrypted_length,plaintext_length,frame_"
                        "plain_limit,frame_count,creation_generation) VALUES(?,?,?,?,?,?,?,?)"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    bind_id(statement.get(), 1, object.object_id);
    bind_id(statement.get(), 2, object.node_id);
    sqlite3_bind_int(statement.get(), 3, static_cast<int>(std::to_underlying(object.role)));
    sqlite3_bind_int64(statement.get(), 4, static_cast<sqlite3_int64>(object.encrypted_length));
    sqlite3_bind_int64(statement.get(), 5, static_cast<sqlite3_int64>(object.plaintext_length));
    sqlite3_bind_int(statement.get(), 6, static_cast<int>(object.frame_plain_limit));
    sqlite3_bind_int(statement.get(), 7, static_cast<int>(object.frame_count));
    sqlite3_bind_int64(statement.get(), 8, static_cast<sqlite3_int64>(object.creation_generation));
    return map_status(sqlite3_step(statement.get()));
}

DbResult<std::vector<ObjectRecord>> Database::object_references() const noexcept
{
    DbResult<std::vector<ObjectRecord>> result{Ok, {}};
    Statement statement{handle_,
                        "SELECT "
                        "object_id,node_id,role,encrypted_length,plaintext_length,frame_plain_"
                        "limit,frame_count,creation_generation FROM objects ORDER BY object_id"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto object_id = column_id(statement.get(), 0);
        const auto node_id = column_id(statement.get(), 1);
        if (!object_id || !node_id) return {WrongKeyOrCorrupt, {}};
        const auto role = optional_integer<uint8_t>(statement.get(), 2);
        const auto encrypted_length = optional_integer<uint64_t>(statement.get(), 3);
        const auto plaintext_length = optional_integer<uint64_t>(statement.get(), 4);
        const auto frame_plain_limit = optional_integer<uint32_t>(statement.get(), 5);
        const auto frame_count = optional_integer<uint32_t>(statement.get(), 6);
        const auto generation = optional_integer<uint64_t>(statement.get(), 7);
        if (!role.has_value() || *role < std::to_underlying(ObjectRole::OriginalImage) ||
            *role > std::to_underlying(ObjectRole::OriginalVideo) ||
            !encrypted_length.has_value() || *encrypted_length == 0 ||
            !plaintext_length.has_value() || !frame_plain_limit.has_value() ||
            *frame_plain_limit == 0 || *frame_plain_limit > 1048576 || !frame_count.has_value() ||
            *frame_count == 0 || *frame_count > 1048576 || !generation.has_value())
            return {WrongKeyOrCorrupt, {}};
        ObjectRecord object{*object_id,        *node_id,          static_cast<ObjectRole>(*role),
                            *encrypted_length, *plaintext_length, *frame_plain_limit,
                            *frame_count,      *generation};
        if (result.value.size() >= 3'000'000) return {WrongKeyOrCorrupt, {}};
        result.value.emplace_back(std::move(object));
    }
    return result;
}

DbStatus Database::commit_object_create(ObjectRecord object) noexcept
{
    if (!handle_) return InvalidArgument;
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return status;
    const auto current = settings();
    if (current.status != Ok || current.value.app_generation ==
                                    static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        exec(handle_, "ROLLBACK");
        return current.status == Ok ? Constraint : current.status;
    }
    object.creation_generation = current.value.app_generation + 1;
    status = insert_object(object);
    if (status == Ok) {
        Statement generation{handle_, "UPDATE vault_meta SET app_generation=? WHERE singleton=1"};
        if (!generation.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            sqlite3_bind_int64(generation.get(), 1,
                               static_cast<sqlite3_int64>(object.creation_generation));
            status = map_status(sqlite3_step(generation.get()));
        }
    }
    if (status == Ok) status = exec(handle_, "COMMIT");
    if (status != Ok) exec(handle_, "ROLLBACK");
    return status;
}

DbResult<std::optional<Id>> Database::commit_object_replace(ObjectRecord object) noexcept
{
    if (!handle_ || !id_valid(object.node_id)) return {InvalidArgument, std::nullopt};
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return {status, std::nullopt};
    std::optional<Id> old;
    {
        Statement find{handle_, "SELECT object_id FROM objects WHERE node_id=? AND role=?"};
        if (!find.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            bind_id(find.get(), 1, object.node_id);
            sqlite3_bind_int(find.get(), 2, static_cast<int>(std::to_underlying(object.role)));
            const int step = sqlite3_step(find.get());
            if (step == SQLITE_ROW)
                old = column_id(find.get(), 0);
            else if (step != SQLITE_DONE)
                status = map_status(step);
        }
    }
    const auto current = settings();
    if (status == Ok && current.status != Ok) status = current.status;
    if (status == Ok &&
        current.value.app_generation == static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))
        status = Constraint;
    if (status == Ok && old) {
        Statement erase{handle_, "DELETE FROM objects WHERE object_id=?"};
        if (!erase.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            bind_id(erase.get(), 1, *old);
            status = map_status(sqlite3_step(erase.get()));
        }
    }
    if (status == Ok) {
        object.creation_generation = current.value.app_generation + 1;
        status = insert_object(object);
    }
    if (status == Ok) {
        Statement generation{handle_, "UPDATE vault_meta SET app_generation=app_generation+1 "
                                      "WHERE singleton=1"};
        status = generation.get() ? map_status(sqlite3_step(generation.get()))
                                  : map_status(sqlite3_extended_errcode(handle_));
    }
    if (status == Ok) status = exec(handle_, "COMMIT");
    if (status != Ok) {
        exec(handle_, "ROLLBACK");
        return {status, std::nullopt};
    }
    return {Ok, old};
}

DbResult<std::optional<Id>> Database::commit_object_delete(const Id& node_id,
                                                           ObjectRole role) noexcept
{
    if (!handle_ || !id_valid(node_id)) return {InvalidArgument, std::nullopt};
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return {status, std::nullopt};
    std::optional<Id> old;
    {
        Statement find{handle_, "SELECT object_id FROM objects WHERE node_id=? AND role=?"};
        if (!find.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            bind_id(find.get(), 1, node_id);
            sqlite3_bind_int(find.get(), 2, static_cast<int>(std::to_underlying(role)));
            const int step = sqlite3_step(find.get());
            if (step == SQLITE_ROW)
                old = column_id(find.get(), 0);
            else if (step != SQLITE_DONE)
                status = map_status(step);
        }
    }
    if (status == Ok && old) {
        Statement erase{handle_, "DELETE FROM objects WHERE object_id=?"};
        if (!erase.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            bind_id(erase.get(), 1, *old);
            status = map_status(sqlite3_step(erase.get()));
        }
    }
    if (status == Ok && old) {
        Statement generation{handle_, "UPDATE vault_meta SET app_generation=app_generation+1 "
                                      "WHERE singleton=1"};
        status = generation.get() ? map_status(sqlite3_step(generation.get()))
                                  : map_status(sqlite3_extended_errcode(handle_));
    }
    if (status == Ok) status = exec(handle_, "COMMIT");
    if (status != Ok) {
        exec(handle_, "ROLLBACK");
        return {status, std::nullopt};
    }
    return {Ok, old};
}

DbResult<bool> Database::object_is_referenced(const Id& object_id) const noexcept
{
    if (!handle_ || !id_valid(object_id)) return {InvalidArgument, false};
    Statement statement{handle_, "SELECT 1 FROM objects WHERE object_id=?"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), false};
    bind_id(statement.get(), 1, object_id);
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_ROW) return {Ok, true};
    if (step == SQLITE_DONE) return {Ok, false};
    return {map_status(step), false};
}

DbResult<std::vector<Id>> Database::incomplete_media_nodes() const noexcept
{
    DbResult<std::vector<Id>> result{Ok, {}};
    // Derived objects are optional. Originals must exist and agree with the
    // owning media's logical size; galleries cannot own media objects.
    Statement query{handle_,
                    "SELECT n.node_id FROM nodes n WHERE "
                    "(n.node_type IN (1,2) AND NOT EXISTS (SELECT 1 FROM objects o WHERE "
                    "o.node_id=n.node_id AND o.role=CASE n.node_type WHEN 1 THEN 1 ELSE 4 END "
                    "AND o.plaintext_length=n.original_size)) OR EXISTS (SELECT 1 FROM objects o "
                    "WHERE o.node_id=n.node_id AND NOT ((n.node_type=1 AND o.role IN (1,2)) "
                    "OR (n.node_type=2 AND o.role IN (3,4))))"};
    if (!query.get()) return {IoError, {}};
    for (;;) {
        const int step = sqlite3_step(query.get());
        if (step == SQLITE_DONE) return result;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto id = column_id(query.get(), 0);
        if (!id) return {WrongKeyOrCorrupt, {}};
        result.value.push_back(*id);
    }
}

DbStatus Database::add_tag(int64_t tag_id, std::string_view display_name,
                           std::string_view canonical_name) noexcept
{
    if (!handle_ || tag_id <= 0 || display_name.empty() || display_name.size() > 65535 ||
        canonical_name.empty() || canonical_name.size() > 65535)
        return InvalidArgument;
    Statement statement{handle_,
                        "INSERT INTO tags(tag_id,display_name,canonical_name) VALUES(?,?,?)"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    sqlite3_bind_int64(statement.get(), 1, tag_id);
    sqlite3_bind_text(statement.get(), 2, display_name.data(),
                      static_cast<int>(display_name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(statement.get(), 3, canonical_name.data(),
                      static_cast<int>(canonical_name.size()), SQLITE_TRANSIENT);
    return map_status(sqlite3_step(statement.get()));
}

DbStatus Database::assign_tag(const Id& node_id, int64_t tag_id) noexcept
{
    if (!handle_ || !id_valid(node_id) || tag_id <= 0) return InvalidArgument;
    Statement statement{handle_, "INSERT INTO node_tags(node_id,tag_id) VALUES(?,?)"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    bind_id(statement.get(), 1, node_id);
    sqlite3_bind_int64(statement.get(), 2, tag_id);
    return map_status(sqlite3_step(statement.get()));
}

DbStatus Database::write_bundles(const IndexNode& root, const VaultSettings& settings) noexcept
{
    if (settings.tag_bundles.size() > INDEX_MAX_TAGS) return Constraint;
    for (const auto& bundle : settings.tag_bundles)
        if (const auto result = write_bundle_definition(handle_, bundle); result != Ok)
            return result;
    const auto walk = [this](auto&& self, const IndexNode& node) -> DbStatus {
        for (size_t i = 0; i < node.tag_bundles.size(); ++i) {
            Statement insert{handle_,
                             "INSERT INTO node_bundles(node_id,bundle_id,position) VALUES(?,?,?)"};
            if (!insert.get()) return IoError;
            bind_id(insert.get(), 1, node.node_id);
            bind_id(insert.get(), 2, node.tag_bundles[i]);
            sqlite3_bind_int64(insert.get(), 3, static_cast<int64_t>(i));
            if (const auto r = map_status(sqlite3_step(insert.get())); r != Ok) return r;
        }
        for (const auto& child : node.children)
            if (const auto r = self(self, child); r != Ok) return r;
        return Ok;
    };
    return walk(walk, root);
}

DbStatus Database::read_bundles(IndexNode& root, VaultSettings& settings) const noexcept
{
    Statement definitions{handle_, "SELECT bundle_id,name FROM tag_bundles ORDER BY rowid"};
    if (!definitions.get()) return IoError;
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(definitions.get())) == SQLITE_ROW) {
        if (settings.tag_bundles.size() >= INDEX_MAX_TAGS ||
            sqlite3_column_bytes(definitions.get(), 0) != 16)
            return Constraint;
        TagBundle bundle;
        std::copy_n(static_cast<const uint8_t*>(sqlite3_column_blob(definitions.get(), 0)), 16,
                    bundle.id.begin());
        bundle.name = column_text(definitions.get(), 1);
        if (const auto result = read_bundle_members(handle_, bundle); result != Ok) return result;
        settings.tag_bundles.push_back(std::move(bundle));
    }
    if (step != SQLITE_DONE) return map_status(step);
    const auto walk = [this, &settings](auto&& self, IndexNode& node) -> DbStatus {
        if (const auto result = read_node_assignments(handle_, node); result != Ok) return result;
        if (!verify_bundle_tags(node, settings)) return Constraint;
        for (auto& child : node.children)
            if (const auto r = self(self, child); r != Ok) return r;
        return Ok;
    };
    return walk(walk, root);
}

DbResult<std::vector<crypto::SecureString>> Database::node_tags(const Id& node_id) const noexcept
{
    DbResult<std::vector<crypto::SecureString>> result{Ok, {}};
    if (!handle_ || !id_valid(node_id)) return {InvalidArgument, {}};
    Statement statement{
        handle_, "SELECT COALESCE(nt.display_name,t.display_name) FROM tags t JOIN node_tags nt ON "
                 "nt.tag_id=t.tag_id WHERE nt.node_id=? ORDER BY nt.tag_order,nt.rowid"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    bind_id(statement.get(), 1, node_id);
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0));
        const int size = sqlite3_column_bytes(statement.get(), 0);
        if (!text || size < 1 || size > 65535 || result.value.size() >= INDEX_MAX_TAGS)
            return {WrongKeyOrCorrupt, {}};
        result.value.emplace_back(std::string_view{text, static_cast<size_t>(size)});
    }
    return result;
}

DbStatus Database::add_tag_category(const TagCategoryRecord& category) noexcept
{
    if (!handle_ || category.category_id <= 0 || category.display_name.empty() ||
        category.display_name.size() > 64 || category.swatch > 15 || category.fields.size() > 16)
        return InvalidArgument;
    if (!count_below(handle_, "SELECT count(*) FROM tag_categories", 256)) return Constraint;
    for (const auto& field : category.fields)
        if (field.empty() || field.size() > 64) return InvalidArgument;
    auto status = exec(handle_, "BEGIN IMMEDIATE");
    if (status != Ok) return status;
    {
        Statement insert{
            handle_, "INSERT INTO tag_categories(category_id,display_name,swatch) VALUES(?,?,?)"};
        if (!insert.get())
            status = map_status(sqlite3_extended_errcode(handle_));
        else {
            sqlite3_bind_int64(insert.get(), 1, category.category_id);
            sqlite3_bind_text(insert.get(), 2, category.display_name.view().data(),
                              static_cast<int>(category.display_name.size()), SQLITE_TRANSIENT);
            sqlite3_bind_int(insert.get(), 3, category.swatch);
            status = map_status(sqlite3_step(insert.get()));
        }
    }
    for (size_t i = 0; status == Ok && i < category.fields.size(); ++i) {
        Statement field{
            handle_,
            "INSERT INTO category_fields(category_id,field_order,display_name) VALUES(?,?,?)"};
        if (!field.get()) {
            status = map_status(sqlite3_extended_errcode(handle_));
            break;
        }
        sqlite3_bind_int64(field.get(), 1, category.category_id);
        sqlite3_bind_int64(field.get(), 2, static_cast<sqlite3_int64>(i));
        sqlite3_bind_text(field.get(), 3, category.fields[i].view().data(),
                          static_cast<int>(category.fields[i].size()), SQLITE_TRANSIENT);
        status = map_status(sqlite3_step(field.get()));
    }
    if (status == Ok) status = exec(handle_, "COMMIT");
    if (status != Ok) exec(handle_, "ROLLBACK");
    return status;
}

DbResult<std::vector<TagCategoryRecord>> Database::tag_categories() const noexcept
{
    DbResult<std::vector<TagCategoryRecord>> result{Ok, {}};
    Statement categories{
        handle_, "SELECT category_id,display_name,swatch FROM tag_categories ORDER BY category_id"};
    if (!categories.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    for (;;) {
        const int step = sqlite3_step(categories.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(categories.get(), 1));
        const int size = sqlite3_column_bytes(categories.get(), 1);
        if (!name || size < 1) return {WrongKeyOrCorrupt, {}};
        TagCategoryRecord category;
        category.category_id = sqlite3_column_int64(categories.get(), 0);
        category.display_name = std::string_view{name, static_cast<size_t>(size)};
        category.swatch = static_cast<uint8_t>(sqlite3_column_int(categories.get(), 2));
        Statement fields{
            handle_,
            "SELECT display_name FROM category_fields WHERE category_id=? ORDER BY field_order"};
        if (!fields.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
        sqlite3_bind_int64(fields.get(), 1, category.category_id);
        while (sqlite3_step(fields.get()) == SQLITE_ROW) {
            const auto* field = reinterpret_cast<const char*>(sqlite3_column_text(fields.get(), 0));
            const int field_size = sqlite3_column_bytes(fields.get(), 0);
            if (!field || field_size < 1) return {WrongKeyOrCorrupt, {}};
            category.fields.emplace_back(std::string_view{field, static_cast<size_t>(field_size)});
        }
        result.value.push_back(std::move(category));
    }
    return result;
}

DbStatus Database::set_tag_field_value(const TagFieldValueRecord& value) noexcept
{
    if (!handle_ || value.tag_id <= 0 || value.category_id <= 0 || value.field_order > 15 ||
        value.value.size() > 256)
        return InvalidArgument;
    if (!count_below(handle_, "SELECT count(*) FROM tag_field_values", 16384)) return Constraint;
    Statement statement{
        handle_,
        "INSERT INTO tag_field_values(tag_id,category_id,field_order,value) VALUES(?,?,?,?) ON "
        "CONFLICT(tag_id,category_id,field_order) DO UPDATE SET value=excluded.value"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    sqlite3_bind_int64(statement.get(), 1, value.tag_id);
    sqlite3_bind_int64(statement.get(), 2, value.category_id);
    sqlite3_bind_int64(statement.get(), 3, value.field_order);
    sqlite3_bind_text(statement.get(), 4, value.value.view().data(),
                      static_cast<int>(value.value.size()), SQLITE_TRANSIENT);
    return map_status(sqlite3_step(statement.get()));
}

DbResult<std::vector<TagFieldValueRecord>> Database::tag_field_values(int64_t tag_id) const noexcept
{
    DbResult<std::vector<TagFieldValueRecord>> result{Ok, {}};
    if (!handle_ || tag_id <= 0) return {InvalidArgument, {}};
    Statement statement{handle_, "SELECT category_id,field_order,value FROM tag_field_values WHERE "
                                 "tag_id=? ORDER BY category_id,field_order"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    sqlite3_bind_int64(statement.get(), 1, tag_id);
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 2));
        const int size = sqlite3_column_bytes(statement.get(), 2);
        if (!text && size != 0) return {WrongKeyOrCorrupt, {}};
        TagFieldValueRecord value;
        value.tag_id = tag_id;
        value.category_id = sqlite3_column_int64(statement.get(), 0);
        value.field_order = static_cast<uint32_t>(sqlite3_column_int(statement.get(), 1));
        value.value = std::string_view{text ? text : "", static_cast<size_t>(size)};
        result.value.push_back(std::move(value));
    }
    return result;
}

DbStatus Database::set_tag_description(int64_t tag_id, std::string_view description) noexcept
{
    if (!handle_ || tag_id <= 0 || description.size() > 512) return InvalidArgument;
    Statement statement{handle_, "INSERT INTO tag_descriptions(tag_id,description) VALUES(?,?) ON "
                                 "CONFLICT(tag_id) DO UPDATE SET description=excluded.description"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    sqlite3_bind_int64(statement.get(), 1, tag_id);
    sqlite3_bind_text(statement.get(), 2, description.data(), static_cast<int>(description.size()),
                      SQLITE_TRANSIENT);
    return map_status(sqlite3_step(statement.get()));
}

DbResult<std::optional<crypto::SecureString>>
Database::tag_description(int64_t tag_id) const noexcept
{
    if (!handle_ || tag_id <= 0) return {InvalidArgument, std::nullopt};
    Statement statement{handle_, "SELECT description FROM tag_descriptions WHERE tag_id=?"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), std::nullopt};
    sqlite3_bind_int64(statement.get(), 1, tag_id);
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE) return {Ok, std::nullopt};
    if (step != SQLITE_ROW) return {map_status(step), std::nullopt};
    const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0));
    const int size = sqlite3_column_bytes(statement.get(), 0);
    if (!text && size != 0) return {WrongKeyOrCorrupt, std::nullopt};
    return {Ok,
            crypto::SecureString{std::string_view{text ? text : "", static_cast<size_t>(size)}}};
}

DbResult<std::vector<TagDescriptionRecord>> Database::tag_descriptions() const noexcept
{
    DbResult<std::vector<TagDescriptionRecord>> result{Ok, {}};
    Statement statement{
        handle_,
        "SELECT COALESCE(d.display_tag,t.display_name),d.description FROM tag_descriptions d "
        "JOIN tags t ON t.tag_id=d.tag_id ORDER BY d.description_order,d.rowid"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        std::array<crypto::SecureString, 2> values;
        for (int column = 0; column < 2; ++column) {
            const auto* text =
                reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), column));
            const int size = sqlite3_column_bytes(statement.get(), column);
            if ((!text && size != 0) || size < (column == 0 ? 1 : 0))
                return {WrongKeyOrCorrupt, {}};
            values[static_cast<size_t>(column)] =
                crypto::SecureString(std::string_view{text ? text : "", static_cast<size_t>(size)});
        }
        result.value.emplace_back(std::move(values[0]), std::move(values[1]));
    }
    return result;
}

DbResult<std::vector<ResolvedTagFieldValueRecord>>
Database::resolved_tag_field_values() const noexcept
{
    DbResult<std::vector<ResolvedTagFieldValueRecord>> result{Ok, {}};
    Statement statement{
        handle_,
        "SELECT "
        "COALESCE(v.display_tag,t.display_name),COALESCE(v.display_field,f.display_name),v.value "
        "FROM tag_field_values v JOIN tags t ON t.tag_id=v.tag_id "
        "JOIN category_fields f ON f.category_id=v.category_id AND "
        "f.field_order=v.field_order ORDER BY v.value_order,"
        "v.category_id,v.field_order"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        std::array<crypto::SecureString, 3> values;
        for (int column = 0; column < 3; ++column) {
            const auto* text =
                reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), column));
            const int size = sqlite3_column_bytes(statement.get(), column);
            if ((!text && size != 0) || size < (column < 2 ? 1 : 0)) return {WrongKeyOrCorrupt, {}};
            values[static_cast<size_t>(column)] =
                crypto::SecureString(std::string_view{text ? text : "", static_cast<size_t>(size)});
        }
        result.value.emplace_back(std::move(values[0]), std::move(values[1]), std::move(values[2]));
    }
    return result;
}

DbStatus Database::set_settings(const SettingsRecord& settings) noexcept
{
    if (!handle_ || settings.default_sort > 7 || settings.migrated_index_version > 13)
        return InvalidArgument;
    Statement statement{handle_,
                        "UPDATE vault_meta SET "
                        "app_generation=?,default_sort=?,tiles_show_tags=?,migrated_index_version=?"
                        ",migrated_probe_caps=?,migrated_thumb_side=? WHERE singleton=1"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    sqlite3_bind_int64(statement.get(), 1, static_cast<sqlite3_int64>(settings.app_generation));
    sqlite3_bind_int(statement.get(), 2, settings.default_sort);
    sqlite3_bind_int(statement.get(), 3, settings.tiles_show_tags ? 1 : 0);
    sqlite3_bind_int(statement.get(), 4, settings.migrated_index_version);
    sqlite3_bind_int(statement.get(), 5, settings.migrated_probe_caps);
    sqlite3_bind_int(statement.get(), 6, settings.migrated_thumb_side);
    if (const int step = sqlite3_step(statement.get()); step != SQLITE_DONE)
        return map_status(step);
    return sqlite3_changes(handle_) == 1 ? Ok : WrongKeyOrCorrupt;
}

DbResult<SettingsRecord> Database::settings() const noexcept
{
    Statement statement{
        handle_, "SELECT "
                 "app_generation,default_sort,tiles_show_tags,migrated_index_version,migrated_"
                 "probe_caps,migrated_thumb_side FROM vault_meta WHERE singleton=1"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    if (sqlite3_step(statement.get()) != SQLITE_ROW) return {WrongKeyOrCorrupt, {}};
    SettingsRecord result{static_cast<uint64_t>(sqlite3_column_int64(statement.get(), 0)),
                          static_cast<uint8_t>(sqlite3_column_int(statement.get(), 1)),
                          sqlite3_column_int(statement.get(), 2) != 0,
                          static_cast<uint8_t>(sqlite3_column_int(statement.get(), 3)),
                          static_cast<uint16_t>(sqlite3_column_int(statement.get(), 4)),
                          static_cast<uint16_t>(sqlite3_column_int(statement.get(), 5))};
    return {Ok, result};
}

DbStatus Database::add_saved_search(const SavedSearchRecord& search) noexcept
{
    if (!handle_ || search.search_id <= 0 || search.display_name.empty() ||
        search.display_name.size() > 255 || search.query.size() > 1048576)
        return InvalidArgument;
    if (!count_below(handle_, "SELECT count(*) FROM saved_searches", 4096)) return Constraint;
    Statement statement{handle_,
                        "INSERT INTO saved_searches(search_id,display_name,query) VALUES(?,?,?)"};
    if (!statement.get()) return map_status(sqlite3_extended_errcode(handle_));
    sqlite3_bind_int64(statement.get(), 1, search.search_id);
    sqlite3_bind_text(statement.get(), 2, search.display_name.view().data(),
                      static_cast<int>(search.display_name.size()), SQLITE_TRANSIENT);
    sqlite3_bind_blob(statement.get(), 3, search.query.data(),
                      static_cast<int>(search.query.size()), SQLITE_TRANSIENT);
    return map_status(sqlite3_step(statement.get()));
}

DbResult<std::vector<SavedSearchRecord>> Database::saved_searches() const noexcept
{
    DbResult<std::vector<SavedSearchRecord>> result{Ok, {}};
    Statement statement{
        handle_, "SELECT search_id,display_name,query FROM saved_searches ORDER BY search_id"};
    if (!statement.get()) return {map_status(sqlite3_extended_errcode(handle_)), {}};
    for (;;) {
        const int step = sqlite3_step(statement.get());
        if (step == SQLITE_DONE) break;
        if (step != SQLITE_ROW) return {map_status(step), {}};
        const auto* name = reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 1));
        const auto* query = static_cast<const uint8_t*>(sqlite3_column_blob(statement.get(), 2));
        const int name_size = sqlite3_column_bytes(statement.get(), 1);
        const int query_size = sqlite3_column_bytes(statement.get(), 2);
        if (!name || name_size < 1 || query_size < 0 || (query_size > 0 && !query))
            return {WrongKeyOrCorrupt, {}};
        SavedSearchRecord item;
        item.search_id = sqlite3_column_int64(statement.get(), 0);
        item.display_name = std::string_view{name, static_cast<size_t>(name_size)};
        if (!item.query.assign({query, static_cast<size_t>(query_size)})) return {IoError, {}};
        result.value.push_back(std::move(item));
    }
    return result;
}

DbStatus Database::backup_to(const std::filesystem::path& destination,
                             std::span<const uint8_t, crypto::KEY_SIZE> database_key) const noexcept
{
    if (!handle_) return InvalidArgument;
    if (std::error_code path_error; std::filesystem::exists(destination, path_error) || path_error)
        return IoError;
    std::array<uint8_t, 8> random{};
    if (!crypto::fill_random(random)) return IoError;
    std::string suffix;
    suffix.reserve(16);
    for (const auto byte : random)
        suffix += std::format("{:02x}", byte);
    const auto parent =
        destination.parent_path().empty() ? std::filesystem::path{"."} : destination.parent_path();
    const auto temporary = parent / (destination.filename().string() + ".partial-" + suffix);
    const int claimed = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (claimed < 0) return IoError;
    ::close(claimed);
    const auto remove_temporary = [&] {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
    };
    auto target = open_raw(temporary, database_key, SQLITE_OPEN_READWRITE);
    if (!target.database) {
        remove_temporary();
        return target.status;
    }
    if (const auto status = copy_database(handle_, target.database->handle_);
        status != Ok || !database_healthy(*target.database)) {
        target.database.reset();
        remove_temporary();
        return status == Ok ? WrongKeyOrCorrupt : status;
    }
    target.database.reset();
    if (!publish_backup(temporary, destination, parent)) {
        remove_temporary();
        return IoError;
    }
    return Ok;
}

DbStatus Database::backup_to(const VaultRoot& destination,
                             std::span<const uint8_t, crypto::KEY_SIZE> database_key) const noexcept
{
    if (!handle_ || destination.native_handle() < 0) return InvalidArgument;
    const auto path = std::filesystem::path{
        std::format("/proc/self/fd/{}/vault.db", destination.native_handle())};
    auto target = open_raw(path, database_key, SQLITE_OPEN_READWRITE);
    if (!target.database) return target.status;
    if (const auto copied = copy_database(handle_, target.database->handle_);
        copied != Ok || !database_healthy(*target.database))
        return copied == Ok ? WrongKeyOrCorrupt : copied;
    target.database.reset();
    return destination.sync_database() ? Ok : IoError;
}

DbStatus set_database_user_version_for_test(Database& database, int version) noexcept
{
    if (!database.handle_ || version < 0) return InvalidArgument;
    return exec(database.handle_, std::format("PRAGMA user_version={}", version));
}

DbStatus Database::begin_conversion(const ConversionMarker& marker) noexcept
{
    if (marker.conversion_version == 0) return DbStatus::InvalidArgument;
    if (exec(handle_, "BEGIN IMMEDIATE") != Ok)
        return map_status(sqlite3_extended_errcode(handle_));
    if (constexpr std::string_view create =
        "CREATE TABLE IF NOT EXISTS conversion_state("
        "singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
        "source_fingerprint BLOB NOT NULL CHECK(length(source_fingerprint)=32),"
        "conversion_version INTEGER NOT NULL CHECK(conversion_version>0))";
        exec(handle_, create) != Ok) {
        exec(handle_, "ROLLBACK");
        return map_status(sqlite3_extended_errcode(handle_));
    }
    if (constexpr std::string_view create_nodes =
        "CREATE TABLE IF NOT EXISTS conversion_nodes("
        "source_node_id BLOB PRIMARY KEY CHECK(length(source_node_id)=16),"
        "destination_node_id BLOB NOT NULL UNIQUE CHECK(length(destination_node_id)=16)) "
        "WITHOUT ROWID";
        exec(handle_, create_nodes) != Ok) {
        exec(handle_, "ROLLBACK");
        return map_status(sqlite3_extended_errcode(handle_));
    }
    if (Statement insert{
        handle_, "INSERT INTO conversion_state(singleton,source_fingerprint,conversion_version) "
                 "VALUES(1,?,?)"};
        !insert.get() ||
        sqlite3_bind_blob(insert.get(), 1, marker.source_fingerprint.data(),
                          static_cast<int>(marker.source_fingerprint.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_bind_int64(insert.get(), 2, marker.conversion_version) != SQLITE_OK ||
        sqlite3_step(insert.get()) != SQLITE_DONE || exec(handle_, "COMMIT") != Ok) {
        exec(handle_, "ROLLBACK");
        return map_status(sqlite3_extended_errcode(handle_));
    }
    return Ok;
}

DbResult<std::optional<ConversionMarker>> Database::conversion_marker() const noexcept
{
    Statement exists{handle_, "SELECT count(*) FROM sqlite_schema WHERE type='table' AND "
                              "name='conversion_state'"};
    if (!exists.get() || sqlite3_step(exists.get()) != SQLITE_ROW)
        return {map_status(sqlite3_extended_errcode(handle_)), std::nullopt};
    if (sqlite3_column_int(exists.get(), 0) == 0) return {Ok, std::nullopt};
    Statement select{handle_, "SELECT source_fingerprint,conversion_version FROM conversion_state "
                              "WHERE singleton=1"};
    if (!select.get()) return {map_status(sqlite3_extended_errcode(handle_)), std::nullopt};
    const int step = sqlite3_step(select.get());
    if (step == SQLITE_DONE) return {Ok, std::nullopt};
    if (step != SQLITE_ROW || sqlite3_column_bytes(select.get(), 0) != 32 ||
        sqlite3_column_int64(select.get(), 1) <= 0 ||
        sqlite3_column_int64(select.get(), 1) > std::numeric_limits<uint32_t>::max())
        return {DbStatus::WrongKeyOrCorrupt, std::nullopt};
    ConversionMarker marker;
    const auto* fingerprint = static_cast<const uint8_t*>(sqlite3_column_blob(select.get(), 0));
    if (!fingerprint) return {DbStatus::WrongKeyOrCorrupt, std::nullopt};
    std::copy_n(fingerprint, marker.source_fingerprint.size(), marker.source_fingerprint.begin());
    marker.conversion_version = static_cast<uint32_t>(sqlite3_column_int64(select.get(), 1));
    return {Ok, marker};
}

DbResult<std::optional<Id>>
Database::conversion_node_id(const Id& source_node_id) const noexcept
{
    if (!handle_ || !id_valid(source_node_id)) return {InvalidArgument, std::nullopt};
    Statement select{handle_, "SELECT destination_node_id FROM conversion_nodes WHERE "
                              "source_node_id=?"};
    if (!select.get()) return {map_status(sqlite3_extended_errcode(handle_)), std::nullopt};
    bind_id(select.get(), 1, source_node_id);
    const int step = sqlite3_step(select.get());
    if (step == SQLITE_DONE) return {Ok, std::nullopt};
    if (step != SQLITE_ROW || sqlite3_column_bytes(select.get(), 0) != 16)
        return {WrongKeyOrCorrupt, std::nullopt};
    Id result{};
    const auto* bytes = static_cast<const uint8_t*>(sqlite3_column_blob(select.get(), 0));
    if (!bytes) return {WrongKeyOrCorrupt, std::nullopt};
    std::copy_n(bytes, result.size(), result.begin());
    return id_valid(result) ? DbResult<std::optional<Id>>{Ok, result}
                            : DbResult<std::optional<Id>>{WrongKeyOrCorrupt, std::nullopt};
}

DbStatus Database::record_conversion_node(const ConversionNode& node) noexcept
{
    if (!handle_ || !id_valid(node.source_node_id) || !id_valid(node.destination_node_id))
        return InvalidArgument;
    Statement insert{handle_, "INSERT INTO conversion_nodes(source_node_id,destination_node_id) "
                              "VALUES(?,?) ON CONFLICT(source_node_id) DO UPDATE SET "
                              "destination_node_id=excluded.destination_node_id WHERE "
                              "destination_node_id=excluded.destination_node_id"};
    if (!insert.get()) return map_status(sqlite3_extended_errcode(handle_));
    bind_id(insert.get(), 1, node.source_node_id);
    bind_id(insert.get(), 2, node.destination_node_id);
    return map_status(sqlite3_step(insert.get()));
}

DbStatus Database::finish_conversion() noexcept
{
    if (exec(handle_, "BEGIN IMMEDIATE") != Ok)
        return map_status(sqlite3_extended_errcode(handle_));
    if (exec(handle_, "DROP TABLE IF EXISTS conversion_nodes") != Ok ||
        exec(handle_, "DROP TABLE IF EXISTS conversion_state") != Ok ||
        exec(handle_, "COMMIT") != Ok) {
        (void)exec(handle_, "ROLLBACK");
        return map_status(sqlite3_extended_errcode(handle_));
    }
    return Ok;
}

}  // namespace vault::v3
