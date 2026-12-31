#pragma once

#include "app_data_dir.h"
#include <array>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include <windows.h>
#include <bcrypt.h>
#include <winsqlite/winsqlite3.h>

namespace fs_api::upload_history {

inline bool temporary(std::int64_t days) {
    return days == 1 || days == 7 || days == 30;
}

// The server assigns immutable file IDs. Store only a digest of the scoped
// identity and the selected tier. Renames and moves must not affect a match.
using Key = std::array<unsigned char, 32>;
inline std::optional<Key> key(const std::string& server, const std::string& account,
                              const std::string& id, std::uint64_t size) {
    if (server.empty() || account.empty() || id.empty() || !size || size > INT64_MAX) return {};
    auto input = std::to_string(server.size()) + ":" + server +
                 std::to_string(account.size()) + ":" + account + std::to_string(size) + ":" + id;
    Key result;
    if (input.size() > ULONG_MAX ||
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(input.data()),
                   ULONG(input.size()), result.data(), ULONG(result.size())) < 0) return {};
    return result;
}

// One indexed query per eligible file, with one read snapshot for the entire
// paginated listing. Missing, busy or damaged history only means "unknown".
class Index {
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db{nullptr, sqlite3_close};
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement{nullptr, sqlite3_finalize};

    bool bind(const Key& k) {
        return statement && sqlite3_bind_blob(statement.get(), 1, k.data(), int(k.size()), SQLITE_TRANSIENT) == SQLITE_OK;
    }

public:
    explicit Index(bool writing = false) {
        const auto size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
        if (!size) return;
        std::wstring base(size, L'\0');
        const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", base.data(), size);
        if (!n || n >= size) return;
        base.resize(n);
        const auto dir = std::filesystem::path(base) / station::app_data_dir;
        if (!dir.is_absolute()) return;
        if (writing) {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            if (ec) return;
        }
        const auto path = (dir / L"upload-history.sqlite3").u8string();
        const int flags = writing ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READONLY;
        sqlite3* connection = nullptr;
        const int opened = sqlite3_open_v2(reinterpret_cast<const char*>(path.c_str()), &connection, flags, nullptr);
        db.reset(connection);
        if (opened != SQLITE_OK) return;
        sqlite3_busy_timeout(connection, writing ? 1000 : 100);
        const char* init = writing ?
            "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;"
            "CREATE TABLE IF NOT EXISTS uploads (file BLOB PRIMARY KEY, days INTEGER NOT NULL"
            " CHECK(days IN (1,7,30))) WITHOUT ROWID;" : "BEGIN";
        if (sqlite3_exec(connection, init, nullptr, nullptr, nullptr) != SQLITE_OK) return;
        const char* sql = writing ? "INSERT OR REPLACE INTO uploads(file,days) VALUES(?1,?2)"
                                  : "SELECT days FROM uploads WHERE file=?1";
        sqlite3_stmt* query = nullptr;
        if (sqlite3_prepare_v2(connection, sql, -1, &query, nullptr) == SQLITE_OK) statement.reset(query);
    }

    int lookup(const Key& k) {
        if (!bind(k)) return -1;
        auto* query = statement.get();
        int days = -1;
        if (sqlite3_step(query) == SQLITE_ROW && sqlite3_column_type(query, 0) == SQLITE_INTEGER) {
            const auto value = sqlite3_column_int64(query, 0);
            if (temporary(value)) days = int(value);
        }
        if (sqlite3_reset(query) != SQLITE_OK) statement.reset();
        return days;
    }

    bool put(const Key& k, int days) {
        auto* query = statement.get();
        return bind(k) && sqlite3_bind_int(query, 2, days) == SQLITE_OK &&
               sqlite3_step(query) == SQLITE_DONE && sqlite3_reset(query) == SQLITE_OK;
    }
};

// Reuse a single writer across upload workers. No session lock is held here.
inline void record(const Key& k, int days) {
    static std::mutex mutex;
    static std::optional<Index> writer;
    std::lock_guard guard(mutex);
    if (!writer) writer.emplace(true);
    if (!writer->put(k, days)) writer.reset();
}
} // namespace fs_api::upload_history
