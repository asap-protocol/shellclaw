/**
 * @file memory.c
 * @brief SQLite memory store: schema (memories + FTS5, sessions), save/recall, session CRUD.
 */
#define _POSIX_C_SOURCE 200809L

#include "core/memory.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "sqlite3.h"

#define WARN_RECREATED "Warning: memory DB invalid or corrupted, recreated at %s\n"

static sqlite3 *g_db;
static void (*g_session_delete_hook_for_test)(const char *session_id);
static void (*g_memory_get_row_counts_hook_for_test)(void);
static void (*g_sqlite_entry_hook_for_test)(void);

void session_delete_set_hook_for_test(void (*hook)(const char *session_id))
{
	g_session_delete_hook_for_test = hook;
}

void memory_get_row_counts_set_hook_for_test(void (*hook)(void))
{
	g_memory_get_row_counts_hook_for_test = hook;
}

void memory_sqlite_entry_set_hook_for_test(void (*hook)(void))
{
	g_sqlite_entry_hook_for_test = hook;
}

static void memory_sqlite_entry_probe(void)
{
	if (g_sqlite_entry_hook_for_test)
		g_sqlite_entry_hook_for_test();
}

static const char *SCHEMA_MEMORIES =
	"CREATE TABLE IF NOT EXISTS memories ("
	"  rowid INTEGER PRIMARY KEY,"
	"  key TEXT UNIQUE NOT NULL,"
	"  content TEXT NOT NULL,"
	"  metadata TEXT,"
	"  created_at TEXT,"
	"  updated_at TEXT"
	");";

static const char *SCHEMA_MEMORIES_FTS =
	"CREATE VIRTUAL TABLE IF NOT EXISTS memories_fts USING fts5("
	"  content,"
	"  key,"
	"  content='memories',"
	"  content_rowid='rowid'"
	");";

static const char *TRIGGER_MEMORIES_AI =
	"CREATE TRIGGER IF NOT EXISTS memories_ai AFTER INSERT ON memories BEGIN "
	"  INSERT INTO memories_fts(rowid, content, key) VALUES (new.rowid, new.content, new.key); "
	"END;";

static const char *TRIGGER_MEMORIES_AD =
	"CREATE TRIGGER IF NOT EXISTS memories_ad AFTER DELETE ON memories BEGIN "
	"  INSERT INTO memories_fts(memories_fts, rowid, content, key) VALUES ('delete', old.rowid, old.content, old.key); "
	"END;";

static const char *TRIGGER_MEMORIES_AU =
	"CREATE TRIGGER IF NOT EXISTS memories_au AFTER UPDATE ON memories BEGIN "
	"  INSERT INTO memories_fts(memories_fts, rowid, content, key) VALUES ('delete', old.rowid, old.content, old.key); "
	"  INSERT INTO memories_fts(rowid, content, key) VALUES (new.rowid, new.content, new.key); "
	"END;";

static const char *SCHEMA_SESSIONS =
	"CREATE TABLE IF NOT EXISTS sessions ("
	"  id TEXT PRIMARY KEY,"
	"  messages TEXT NOT NULL DEFAULT '[]',"
	"  created_at TEXT,"
	"  updated_at TEXT"
	");";

static const char *SCHEMA_WEBCHAT =
	"CREATE TABLE IF NOT EXISTS webchat_turns ("
	"  seq INTEGER PRIMARY KEY,"
	"  session TEXT NOT NULL,"
	"  request TEXT NOT NULL,"
	"  text TEXT NOT NULL,"
	"  reply TEXT,"
	"  state INTEGER NOT NULL DEFAULT 0,"
	"  UNIQUE(session, request)"
	");"
	"CREATE INDEX IF NOT EXISTS webchat_session_seq ON webchat_turns (session, seq);"
	"CREATE INDEX IF NOT EXISTS webchat_pending ON webchat_turns (state, seq) WHERE state < 2;";

static const char *SCHEMA_CRON_JOBS =
	"CREATE TABLE IF NOT EXISTS cron_jobs ("
	"  id TEXT PRIMARY KEY,"
	"  schedule TEXT NOT NULL,"
	"  message TEXT NOT NULL,"
	"  channel TEXT,"
	"  recipient TEXT,"
	"  next_run INTEGER NOT NULL,"
	"  enabled INTEGER NOT NULL DEFAULT 1"
	");";

static const char *SCHEMA_CONFIG_KV =
	"CREATE TABLE IF NOT EXISTS config_kv ("
	"  key TEXT PRIMARY KEY,"
	"  value TEXT NOT NULL"
	");";

#define SCHEMA_VERSION "2"

static int run_schema(void)
{
	char *err = NULL;
	if (sqlite3_exec(g_db, SCHEMA_MEMORIES, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, SCHEMA_MEMORIES_FTS, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, TRIGGER_MEMORIES_AI, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, TRIGGER_MEMORIES_AD, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, TRIGGER_MEMORIES_AU, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, SCHEMA_SESSIONS, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, SCHEMA_WEBCHAT, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, SCHEMA_CRON_JOBS, NULL, NULL, &err) != SQLITE_OK) goto fail;
	if (sqlite3_exec(g_db, SCHEMA_CONFIG_KV, NULL, NULL, &err) != SQLITE_OK) goto fail;
	return 0;
fail:
	if (err) sqlite3_free(err);
	return -1;
}

static int run_migration(void)
{
	const char *sql = "INSERT OR REPLACE INTO config_kv(key, value) VALUES('schema_version', ?1)";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, SCHEMA_VERSION, -1, SQLITE_TRANSIENT);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	if (ret != 0) return ret;
	return 0;
}

static int path_exists(const char *path)
{
	struct stat st;
	return stat(path, &st) == 0;
}

int memory_init(const char *path)
{
	if (!path || g_db) return -1;
	int file_existed = path_exists(path);
	int recreated = 0;
	if (sqlite3_open_v2(path, &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
		/* Never delete an existing DB on open failure (permissions, transient I/O). */
		if (file_existed) {
			fprintf(stderr, "Error: cannot open existing memory DB at %s: %s\n",
			        path, g_db ? sqlite3_errmsg(g_db) : "unknown");
			if (g_db) { sqlite3_close(g_db); g_db = NULL; }
			return -1;
		}
		if (g_db) { sqlite3_close(g_db); g_db = NULL; }
		remove(path);
		if (sqlite3_open_v2(path, &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
			if (g_db) sqlite3_close(g_db);
			g_db = NULL;
			return -1;
		}
		recreated = 1;
	}
	sqlite3_exec(g_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
	sqlite3_busy_timeout(g_db, 5000);
	if (run_schema() != 0 || run_migration() != 0) {
		if (file_existed) {
			fprintf(stderr, "Error: memory DB schema mismatch at %s\n", path);
			sqlite3_close(g_db);
			g_db = NULL;
			return -1;
		}
		sqlite3_close(g_db);
		g_db = NULL;
		remove(path);
		if (sqlite3_open_v2(path, &g_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK) {
			if (g_db) sqlite3_close(g_db);
			g_db = NULL;
			return -1;
		}
		sqlite3_exec(g_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);
		sqlite3_busy_timeout(g_db, 5000);
		if (run_schema() != 0 || run_migration() != 0) {
			sqlite3_close(g_db);
			g_db = NULL;
			return -1;
		}
		recreated = 1;
	}
	/* FTS5 integrity-check; step result ignored. */
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, "INSERT INTO memories_fts(memories_fts) VALUES('integrity-check')", -1, &stmt, NULL) == SQLITE_OK) {
		(void)sqlite3_step(stmt);
		sqlite3_finalize(stmt);
	}
	if (recreated) fprintf(stderr, WARN_RECREATED, path);
	return 0;
}

int memory_save(const char *key, const char *content, const char *metadata)
{
	if (!g_db || !key || !content) return -1;
	const char *meta = metadata ? metadata : "";
	const char *sql = "INSERT INTO memories(key, content, metadata, created_at, updated_at) "
		"VALUES(?1, ?2, ?3, datetime('now'), datetime('now')) "
		"ON CONFLICT(key) DO UPDATE SET content=excluded.content, metadata=excluded.metadata, updated_at=datetime('now')";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, content, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, meta, -1, SQLITE_TRANSIENT);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

int memory_recall(const char *query, char *results, size_t max_len, int limit)
{
	if (!g_db || !results || max_len == 0 || !query) return -1;
	memory_sqlite_entry_probe();
	results[0] = '\0';
	if (limit <= 0) limit = 10;
	const char *sql = "SELECT content FROM memories_fts WHERE memories_fts MATCH ?1 ORDER BY rank LIMIT ?2";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, query, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int(stmt, 2, limit);
	size_t len = 0;
	while (sqlite3_step(stmt) == SQLITE_ROW && len < max_len - 1) {
		const char *content = (const char *)sqlite3_column_text(stmt, 0);
		if (content) {
			if (len > 0) {
				if (len + 2 >= max_len) break;
				results[len++] = '\n';
				results[len++] = '\n';
			}
			{
				size_t n = strlen(content);
				size_t remain = max_len - len - 1;
				if (n > remain) n = remain;
				memcpy(results + len, content, n);
				len += n;
				results[len] = '\0';
			}
		}
	}
	sqlite3_finalize(stmt);
	return 0;
}

int session_load(const char *session_id, char *messages_out, size_t max_len)
{
	if (!g_db || !session_id || !messages_out || max_len == 0) return -1;
	messages_out[0] = '\0';
	const char *sql = "SELECT messages FROM sessions WHERE id = ?1";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_TRANSIENT);
	int ret = -1;
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		const char *msg = (const char *)sqlite3_column_text(stmt, 0);
		if (msg) {
			size_t n = strlen(msg);
			/* Refuse silent truncation: a clipped messages blob is invalid JSON
			 * and agent_run would treat the session as empty history. */
			if (n >= max_len) {
				sqlite3_finalize(stmt);
				return SESSION_LOAD_TOO_LARGE;
			}
			memcpy(messages_out, msg, n + 1);
			ret = 0;
		}
	}
	sqlite3_finalize(stmt);
	return ret;
}

int session_save(const char *session_id, const char *messages)
{
	if (!g_db || !session_id || !messages) return -1;
	const char *sql = "INSERT INTO sessions(id, messages, created_at, updated_at) "
		"VALUES(?1, ?2, datetime('now'), datetime('now')) "
		"ON CONFLICT(id) DO UPDATE SET messages=excluded.messages, updated_at=datetime('now')";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, messages, -1, SQLITE_TRANSIENT);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

int session_delete(const char *session_id)
{
	if (g_session_delete_hook_for_test)
		g_session_delete_hook_for_test(session_id);
	if (!g_db || !session_id) return -1;
	memory_sqlite_entry_probe();
	const char *sql = "DELETE FROM sessions WHERE id = ?1";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_TRANSIENT);
	int ret = (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) > 0) ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

int session_list(char **session_ids_out, int max_count)
{
	if (!g_db || !session_ids_out || max_count <= 0) return -1;
	memory_sqlite_entry_probe();
	const char *sql = "SELECT id FROM sessions ORDER BY updated_at DESC";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	int count = 0;
	while (count < max_count && sqlite3_step(stmt) == SQLITE_ROW) {
		const char *id = (const char *)sqlite3_column_text(stmt, 0);
		if (id) {
			session_ids_out[count] = strdup(id);
			if (!session_ids_out[count]) {
				for (int i = 0; i < count; i++) free(session_ids_out[i]);
				sqlite3_finalize(stmt);
				return -1;
			}
			count++;
		}
	}
	sqlite3_finalize(stmt);
	return count;
}

/* WebChat uses single statements on the serialized connection. A provider call
 * can hold agent_lock while the gateway accepts requests and reads receipts. */
int webchat_store_accept(const char *session, const char *request, const char *text)
{
	const char *sql = "INSERT INTO webchat_turns(session, request, text) SELECT ?1, ?2, ?3 "
		"WHERE EXISTS(SELECT 1 FROM webchat_turns WHERE session=?1 AND request=?2) "
		"OR (SELECT count(*) FROM (SELECT 1 FROM webchat_turns WHERE state<2 LIMIT ?4)) < ?4 "
		"ON CONFLICT(session, request) DO UPDATE SET request=excluded.request "
		"RETURNING state<>3 AND text=?3";
	sqlite3_stmt *stmt = NULL;
	if (!g_db) return -1;
	sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
	sqlite3_mutex_enter(mutex);
	int rc = -1;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_bind_text(stmt, 1, session, -1, SQLITE_STATIC) == SQLITE_OK &&
	    sqlite3_bind_text(stmt, 2, request, -1, SQLITE_STATIC) == SQLITE_OK &&
	    sqlite3_bind_text(stmt, 3, text, -1, SQLITE_STATIC) == SQLITE_OK &&
	    sqlite3_bind_int(stmt, 4, WEBCHAT_PENDING_LIMIT) == SQLITE_OK) {
		int step = sqlite3_step(stmt);
		if (step == SQLITE_ROW) {
			int accepted = sqlite3_column_int(stmt, 0);
			if (sqlite3_step(stmt) == SQLITE_DONE)
				rc = accepted ? 0 : WEBCHAT_ACCEPT_CONFLICT;
		} else if (step == SQLITE_DONE) {
			rc = WEBCHAT_ACCEPT_FULL;
		}
	}
	if (sqlite3_finalize(stmt) != SQLITE_OK) rc = -1;
	sqlite3_mutex_leave(mutex);
	return rc;
}

int webchat_store_claim(int64_t *seq, char *session, size_t session_size, char *text, size_t text_size)
{
	const char *sql = "UPDATE webchat_turns SET state=1 WHERE seq=("
		"SELECT seq FROM webchat_turns WHERE state=0 ORDER BY seq LIMIT 1"
		") AND length(CAST(session AS BLOB)) < ?1 AND length(CAST(text AS BLOB)) < ?2 "
		"RETURNING seq, session, text";
	sqlite3_stmt *stmt = NULL;
	if (!g_db || !seq || !session || !text) return -1;
	sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
	sqlite3_mutex_enter(mutex);
	int rc = -1;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_bind_int64(stmt, 1, (sqlite3_int64)session_size) == SQLITE_OK &&
	    sqlite3_bind_int64(stmt, 2, (sqlite3_int64)text_size) == SQLITE_OK) {
		int step = sqlite3_step(stmt);
		if (step == SQLITE_ROW) {
			int64_t claimed = sqlite3_column_int64(stmt, 0);
			const char *saved_session = (const char *)sqlite3_column_text(stmt, 1);
			const char *saved_text = (const char *)sqlite3_column_text(stmt, 2);
			if (saved_session && saved_text) {
				memcpy(session, saved_session, strlen(saved_session) + 1);
				memcpy(text, saved_text, strlen(saved_text) + 1);
				if (sqlite3_step(stmt) == SQLITE_DONE) {
					*seq = claimed;
					rc = 1;
				}
			}
		} else if (step == SQLITE_DONE) {
			rc = 0;
		}
	}
	if (sqlite3_finalize(stmt) != SQLITE_OK) rc = -1;
	sqlite3_mutex_leave(mutex);
	return rc;
}

int webchat_store_finish(int64_t seq, const char *reply)
{
	const char *sql = "UPDATE webchat_turns SET state=2, reply=?1 WHERE seq=?2 AND state=1";
	sqlite3_stmt *stmt = NULL;
	if (!g_db || seq <= 0 || !reply) return -1;
	sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
	sqlite3_mutex_enter(mutex);
	int rc = -1;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) == SQLITE_OK &&
	    sqlite3_bind_text(stmt, 1, reply, -1, SQLITE_STATIC) == SQLITE_OK &&
	    sqlite3_bind_int64(stmt, 2, seq) == SQLITE_OK &&
	    sqlite3_step(stmt) == SQLITE_DONE)
		rc = sqlite3_changes(g_db) == 1 ? 0 : WEBCHAT_FINISH_NOT_RUNNING;
	if (sqlite3_finalize(stmt) != SQLITE_OK) rc = -1;
	sqlite3_mutex_leave(mutex);
	return rc;
}

int webchat_store_recover(void)
{
	/* Do not replay a turn that could already have run a tool. */
	const char *sql = "UPDATE webchat_turns SET state=2, "
		"reply='Gateway restarted before it recorded a reply.' WHERE state=1";
	return g_db && sqlite3_exec(g_db, sql, NULL, NULL, NULL) == SQLITE_OK ? 0 : -1;
}

static int webchat_store_exists(const char *sql, const char *session)
{
	sqlite3_stmt *stmt = NULL;
	if (!g_db || sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
		return -1;
	int rc = -1;
	if (sqlite3_bind_text(stmt, 1, session, -1, SQLITE_STATIC) == SQLITE_OK) {
		int step = sqlite3_step(stmt);
		if (step == SQLITE_ROW) rc = 1;
		if (step == SQLITE_DONE) rc = 0;
	}
	return sqlite3_finalize(stmt) == SQLITE_OK ? rc : -1;
}

int webchat_store_has_history(const char *session)
{
	return webchat_store_exists(
		"SELECT 1 FROM webchat_turns WHERE session=?1 AND state<>3 LIMIT 1", session);
}

int webchat_store_delete(const char *session)
{
	if (!g_db || !session) return -1;
	/* Keep only the receipt and its sequence so an old retry cannot run again. */
	char *sql = sqlite3_mprintf("DELETE FROM sessions WHERE id=%Q;"
		"UPDATE webchat_turns SET text='', reply=NULL, state=3 WHERE session=%Q AND state=2;",
		session, session);
	if (!sql) return -1;

	/* Keep other WebChat requests out of the transaction on this connection. */
	sqlite3_mutex *mutex = sqlite3_db_mutex(g_db);
	sqlite3_mutex_enter(mutex);
	int rc = -1;
	if (sqlite3_exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
		int busy = webchat_store_exists(
			"SELECT 1 FROM webchat_turns WHERE session=?1 AND state<2 LIMIT 1", session);
		if (busy == 1) {
			rc = WEBCHAT_DELETE_BUSY;
		} else if (busy == 0) {
			sqlite3_int64 before = sqlite3_total_changes64(g_db);
			if (sqlite3_exec(g_db, sql, NULL, NULL, NULL) == SQLITE_OK &&
			    sqlite3_exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK)
				rc = sqlite3_total_changes64(g_db) == before ? WEBCHAT_DELETE_NOT_FOUND : 0;
		}
		if (!sqlite3_get_autocommit(g_db))
			sqlite3_exec(g_db, "ROLLBACK", NULL, NULL, NULL);
	}
	sqlite3_mutex_leave(mutex);
	sqlite3_free(sql);
	return rc;
}

int webchat_store_history(const char *session, int64_t after, char *out, size_t size)
{
	const char *sql = "WITH cleared AS (SELECT MAX(seq) AS seq FROM webchat_turns "
		"WHERE session=?1 AND state=3) "
		"SELECT json_object('clearedThrough',seq), 3, 0 FROM cleared WHERE seq IS NOT NULL "
		"UNION ALL SELECT * FROM ("
		"SELECT json_object('seq',seq,'id',request,'text',text,'reply',reply), state, seq "
		"FROM webchat_turns WHERE session=?1 AND state<>3 "
		"AND seq>MAX(?2, COALESCE((SELECT seq FROM cleared),0)) ORDER BY seq LIMIT 32"
		") ORDER BY 3";
	sqlite3_stmt *stmt = NULL;
	if (!g_db || size < 3 || sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK)
		return -1;
	if (sqlite3_bind_text(stmt, 1, session, -1, SQLITE_STATIC) != SQLITE_OK ||
	    sqlite3_bind_int64(stmt, 2, after) != SQLITE_OK) {
		sqlite3_finalize(stmt);
		return -1;
	}
	size_t used = 1;
	out[0] = '[';
	int step;
	int rc = 0;
	while ((step = sqlite3_step(stmt)) == SQLITE_ROW) {
		const char *row = (const char *)sqlite3_column_text(stmt, 0);
		size_t len = (size_t)sqlite3_column_bytes(stmt, 0);
		if (!row || len + 3 > size - used) {
			if (used == 1 || !row) rc = -1;
			break;
		}
		if (used > 1) out[used++] = ',';
		memcpy(out + used, row, len);
		used += len;
		/* The reader must revisit an unfinished turn before advancing. */
		if (sqlite3_column_int(stmt, 1) < 2) break;
	}
	out[used++] = ']';
	out[used] = '\0';
	if (step != SQLITE_DONE && step != SQLITE_ROW) rc = -1;
	return sqlite3_finalize(stmt) == SQLITE_OK ? rc : -1;
}

int config_kv_get(const char *key, char *value_out, size_t max_len)
{
	if (!g_db || !key || !value_out || max_len == 0) return -1;
	value_out[0] = '\0';
	const char *sql = "SELECT value FROM config_kv WHERE key = ?1";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
	int ret = -1;
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		const char *val = (const char *)sqlite3_column_text(stmt, 0);
		if (val) {
			size_t n = strlen(val);
			if (n >= max_len) n = max_len - 1;
			memcpy(value_out, val, n);
			value_out[n] = '\0';
			ret = 0;
		}
	}
	sqlite3_finalize(stmt);
	return ret;
}

int config_kv_set(const char *key, const char *value)
{
	if (!g_db || !key || !value) return -1;
	const char *sql = "INSERT INTO config_kv(key, value) VALUES(?1, ?2) "
		"ON CONFLICT(key) DO UPDATE SET value=excluded.value";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, key, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, value, -1, SQLITE_TRANSIENT);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

static void copy_str_bounded(char *dst, size_t dst_size, const char *src)
{
	if (!dst || dst_size == 0) return;
	if (!src) { dst[0] = '\0'; return; }
	size_t n = strlen(src);
	if (n >= dst_size) n = dst_size - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

static char *dup_sqlite_text(sqlite3_stmt *stmt, int col)
{
	const unsigned char *p;
	int nbytes = sqlite3_column_bytes(stmt, col);
	if (nbytes > CRON_JOB_TEXT_MAX)
		return NULL;
	p = sqlite3_column_text(stmt, col);
	return strdup(p ? (const char *)p : "");
}

/* Copy complete UTF-8 characters. Keep the flag so the scheduler can reject a shortened address. */
static int copy_cron_destination(sqlite3_stmt *stmt, int column, char *dst, size_t capacity)
{
	const unsigned char *text = sqlite3_column_text(stmt, column);
	size_t length = (size_t)sqlite3_column_bytes(stmt, column);
	size_t end = length;
	if (length >= capacity) {
		end = capacity - 1;
		while (end > 0 && (text[end] & 0xc0) == 0x80)
			end--;
	}
	if (text && end) memcpy(dst, text, end);
	dst[end] = '\0';
	return length >= capacity;
}

void cron_job_row_free(cron_job_row_t *row)
{
	if (!row) return;
	free(row->schedule);
	free(row->message);
	row->schedule = NULL;
	row->message = NULL;
}

static int fill_cron_job_row(sqlite3_stmt *stmt, cron_job_row_t *out)
{
	memset(out, 0, sizeof(*out));
	copy_str_bounded(out->id, sizeof(out->id), (const char *)sqlite3_column_text(stmt, 0));
	out->schedule = dup_sqlite_text(stmt, 1);
	out->message = dup_sqlite_text(stmt, 2);
	out->channel_truncated = copy_cron_destination(stmt, 3, out->channel, sizeof(out->channel));
	out->recipient_truncated = copy_cron_destination(stmt, 4, out->recipient, sizeof(out->recipient));
	out->next_run = sqlite3_column_int64(stmt, 5);
	out->enabled = sqlite3_column_int(stmt, 6);
	if (!out->schedule || !out->message) {
		cron_job_row_free(out);
		return -1;
	}
	return 0;
}

int cron_job_create(const char *id, const char *schedule, const char *message,
                    const char *channel, const char *recipient, long long next_run, int enabled)
{
	if (!g_db || !id || !schedule || !message) return -1;
	memory_sqlite_entry_probe();
	/* fill_cron_job_row truncates id[128]; a longer id breaks the due cursor. */
	if (strlen(id) >= sizeof(((cron_job_row_t *)0)->id)) return -1;
	if (strlen(schedule) > (size_t)CRON_JOB_TEXT_MAX) return -1;
	if (strlen(message) > (size_t)CRON_JOB_TEXT_MAX) return -1;
	const char *ch = channel ? channel : "";
	const char *rec = recipient ? recipient : "";
	const char *sql = "INSERT INTO cron_jobs(id, schedule, message, channel, recipient, next_run, enabled) "
		"VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7)";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 2, schedule, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 3, message, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 4, ch, -1, SQLITE_TRANSIENT);
	sqlite3_bind_text(stmt, 5, rec, -1, SQLITE_TRANSIENT);
	sqlite3_bind_int64(stmt, 6, next_run);
	sqlite3_bind_int(stmt, 7, enabled ? 1 : 0);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

int cron_job_delete(const char *id)
{
	if (!g_db || !id) return -1;
	memory_sqlite_entry_probe();
	const char *sql = "DELETE FROM cron_jobs WHERE id = ?1";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	int ret = (sqlite3_step(stmt) == SQLITE_DONE && sqlite3_changes(g_db) > 0) ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

static int cron_job_set_enabled(const char *id, int disable)
{
	if (!g_db || !id) return -1;
	memory_sqlite_entry_probe();
	const char *sql = disable
		? "UPDATE cron_jobs SET enabled = 0 WHERE id = ?1 AND enabled = 1"
		: "UPDATE cron_jobs SET enabled = 1 - enabled WHERE id = ?1";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	int ret = (sqlite3_step(stmt) == SQLITE_DONE &&
		   (disable || sqlite3_changes(g_db) > 0)) ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

int cron_job_toggle(const char *id)
{
	return cron_job_set_enabled(id, 0);
}

int cron_job_disable(const char *id)
{
	return cron_job_set_enabled(id, 1);
}

int cron_job_update_next_run(const char *id, long long next_run)
{
	if (!g_db || !id) return -1;
	const char *sql = "UPDATE cron_jobs SET next_run = ?1 WHERE id = ?2";
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_int64(stmt, 1, next_run);
	sqlite3_bind_text(stmt, 2, id, -1, SQLITE_TRANSIENT);
	int ret = sqlite3_step(stmt) == SQLITE_DONE ? 0 : -1;
	sqlite3_finalize(stmt);
	return ret;
}

static int read_cron_rows(const char *sql, const char *after, cron_job_row_t *out, int max_count)
{
	sqlite3_stmt *stmt = NULL;
	int count = 0, rc;
	if (!g_db || !out || max_count <= 0) return -1;
	memory_sqlite_entry_probe();
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_int(stmt, 1, max_count);
	if (after) sqlite3_bind_text(stmt, 2, after, -1, SQLITE_TRANSIENT);
	while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
		if (fill_cron_job_row(stmt, &out[count]) != 0) break;
		count++;
	}
	sqlite3_finalize(stmt);
	if (rc == SQLITE_DONE) return count;
	for (int i = 0; i < count; i++) cron_job_row_free(&out[i]);
	return -1;
}

int cron_job_list(cron_job_row_t *out, int max_count)
{
	return read_cron_rows("SELECT id, schedule, message, channel, recipient, next_run, enabled "
			      "FROM cron_jobs ORDER BY next_run, id LIMIT ?1", NULL, out, max_count);
}

int cron_job_list_previews(const char *after, cron_job_row_t *out, int max_count)
{
	/* SQLite substr counts Unicode characters and preserves complete UTF-8 sequences. */
	const char *sql = "SELECT id, substr(schedule,1,128) || CASE WHEN length(schedule)>128 THEN '...' ELSE '' END, "
		"substr(message,1,160) || CASE WHEN length(message)>160 THEN '...' ELSE '' END, "
		"channel, recipient, next_run, enabled FROM cron_jobs WHERE id > ?2 ORDER BY id LIMIT ?1";
	return read_cron_rows(sql, after ? after : "", out, max_count);
}

int cron_job_list_due(long long now, const cron_due_key_t *after,
		      cron_due_key_t *out, int max_count)
{
	const char *sql = "SELECT id, next_run, channel, recipient FROM cron_jobs "
		"WHERE next_run <= ?1 AND enabled = 1 "
		"AND (?2 IS NULL OR next_run > ?2 OR (next_run = ?2 AND id > ?3)) "
		"ORDER BY next_run ASC, id ASC LIMIT ?4";
	sqlite3_stmt *stmt = NULL;
	int count = 0;

	if (!g_db || !out || max_count <= 0) return -1;
	memory_sqlite_entry_probe();
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_int64(stmt, 1, now);
	if (after) {
		sqlite3_bind_int64(stmt, 2, after->next_run);
		sqlite3_bind_text(stmt, 3, after->id, -1, SQLITE_TRANSIENT);
	}
	sqlite3_bind_int(stmt, 4, max_count);
	while (count < max_count && sqlite3_step(stmt) == SQLITE_ROW) {
		copy_str_bounded(out[count].id, sizeof(out[count].id),
				 (const char *)sqlite3_column_text(stmt, 0));
		out[count].next_run = sqlite3_column_int64(stmt, 1);
		out[count].channel_truncated = copy_cron_destination(stmt, 2, out[count].channel,
								    sizeof(out[count].channel));
		out[count].recipient_truncated = copy_cron_destination(stmt, 3, out[count].recipient,
								      sizeof(out[count].recipient));
		count++;
	}
	sqlite3_finalize(stmt);
	return count;
}

static int cron_job_select_due(long long now, int use_cursor, long long after_run,
			       const char *after_id, cron_job_row_t *out)
{
	const char *sql;
	sqlite3_stmt *stmt = NULL;
	int ret = 0;

	if (!g_db || !out) return -1;
	if (use_cursor && (!after_id || after_id[0] == '\0')) return -1;
	sql = use_cursor
		? "SELECT id, schedule, message, channel, recipient, next_run, enabled FROM cron_jobs "
		  "WHERE next_run <= ?1 AND enabled = 1 "
		  "AND (next_run > ?2 OR (next_run = ?2 AND id > ?3)) "
		  "ORDER BY next_run ASC, id ASC LIMIT 1"
		: "SELECT id, schedule, message, channel, recipient, next_run, enabled FROM cron_jobs "
		  "WHERE next_run <= ?1 AND enabled = 1 "
		  "ORDER BY next_run ASC, id ASC LIMIT 1";
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_int64(stmt, 1, now);
	if (use_cursor) {
		sqlite3_bind_int64(stmt, 2, after_run);
		sqlite3_bind_text(stmt, 3, after_id, -1, SQLITE_TRANSIENT);
	}
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		if (fill_cron_job_row(stmt, out) != 0) {
			sqlite3_finalize(stmt);
			return -1;
		}
		ret = 1;
	}
	sqlite3_finalize(stmt);
	return ret;
}

int cron_job_get_next_due(long long now, cron_job_row_t *out)
{
	return cron_job_select_due(now, 0, 0, NULL, out);
}

int cron_job_get_next_due_after(long long now, long long after_run, const char *after_id,
				cron_job_row_t *out)
{
	return cron_job_select_due(now, 1, after_run, after_id, out);
}

int cron_job_get_by_id(const char *id, cron_job_row_t *out)
{
	const char *sql;
	sqlite3_stmt *stmt = NULL;
	int ret = 0;

	if (!g_db || !id || !out) return -1;
	memory_sqlite_entry_probe();
	sql = "SELECT id, schedule, message, channel, recipient, next_run, enabled FROM cron_jobs WHERE id = ?1";
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	sqlite3_bind_text(stmt, 1, id, -1, SQLITE_TRANSIENT);
	if (sqlite3_step(stmt) == SQLITE_ROW) {
		if (fill_cron_job_row(stmt, out) != 0) {
			sqlite3_finalize(stmt);
			return -1;
		}
		ret = 1;
	}
	sqlite3_finalize(stmt);
	return ret;
}

void memory_cleanup(void)
{
	if (g_db) {
		sqlite3_close(g_db);
		g_db = NULL;
	}
}

static int count_table(const char *sql, int *out_count)
{
	sqlite3_stmt *stmt = NULL;
	if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
	if (sqlite3_step(stmt) != SQLITE_ROW) {
		sqlite3_finalize(stmt);
		return -1;
	}
	*out_count = sqlite3_column_int(stmt, 0);
	sqlite3_finalize(stmt);
	return 0;
}

int memory_get_row_counts(int *sessions_out, int *memories_out, int *cron_jobs_out)
{
	if (g_memory_get_row_counts_hook_for_test)
		g_memory_get_row_counts_hook_for_test();
	if (!g_db) return -1;
	if (sessions_out) {
		if (count_table("SELECT COUNT(*) FROM sessions", sessions_out) != 0) return -1;
	}
	if (memories_out) {
		if (count_table("SELECT COUNT(*) FROM memories", memories_out) != 0) return -1;
	}
	if (cron_jobs_out) {
		if (count_table("SELECT COUNT(*) FROM cron_jobs", cron_jobs_out) != 0) return -1;
	}
	return 0;
}
