/**
 * @file memory.h
 * @brief SQLite-backed memory store: long-term memories (FTS5) and session history.
 */

#ifndef SHELLCLAW_MEMORY_H
#define SHELLCLAW_MEMORY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize memory store at the given DB path. Creates file and schema if missing.
 *
 * @param path Path to SQLite database (e.g. ~/.shellclaw/memory.db); caller must expand ~.
 * @return 0 on success, non-zero on error.
 */
int memory_init(const char *path);

/**
 * Save or update a long-term memory by key.
 *
 * @param key     Unique key for the memory.
 * @param content Text content (stored and indexed for FTS5).
 * @param metadata Optional JSON metadata (may be NULL).
 * @return 0 on success, non-zero on error.
 */
int memory_save(const char *key, const char *content, const char *metadata);

/**
 * Recall memories matching the query using FTS5 (BM25). Writes up to max_len bytes
 * into results; multiple memories are formatted as newline-separated or JSON array.
 *
 * @param query   FTS5 search query.
 * @param results Output buffer.
 * @param max_len Size of results buffer.
 * @param limit   Maximum number of memories to return.
 * @return 0 on success, non-zero on error.
 */
int memory_recall(const char *query, char *results, size_t max_len, int limit);

/**
 * Stored session JSON does not fit the caller buffer. messages_out is left empty.
 * Distinct from "not found" so callers can skip persist instead of overwriting.
 */
#define SESSION_LOAD_TOO_LARGE (-2)

/**
 * Load session messages by session ID (e.g. "cli:default" or "telegram:123456789").
 *
 * @param session_id   Session identifier.
 * @param messages_out Output buffer for JSON array of messages; caller must free if allocated.
 * @param max_len      Size of messages_out buffer (or 0 if messages_out is to be allocated by implementation).
 * @return 0 on success, SESSION_LOAD_TOO_LARGE if the blob does not fit max_len,
 *         -1 if not found or error.
 *
 * Example: `if (session_load(id, buf, sizeof(buf)) == SESSION_LOAD_TOO_LARGE) skip_save;`
 */
int session_load(const char *session_id, char *messages_out, size_t max_len);

/**
 * Save (upsert) session messages by session ID.
 *
 * @param session_id Session identifier.
 * @param messages   JSON array of messages.
 * @return 0 on success, non-zero on error.
 */
int session_save(const char *session_id, const char *messages);

/**
 * Delete a session by ID.
 *
 * @param session_id Session identifier.
 * @return 0 on success, non-zero on error.
 */
int session_delete(const char *session_id);

/**
 * Test-only: invoke @p hook from session_delete before the SQL DELETE.
 * Pass NULL to clear. Used by dispatch tests to assert /reset holds the
 * agent mutex (see #54).
 */
void session_delete_set_hook_for_test(void (*hook)(const char *session_id));

/**
 * Test-only: invoke @p hook from memory_get_row_counts before the COUNT queries.
 * Pass NULL to clear. Used by ASAP server tests to assert state.query holds
 * the agent mutex (see #60).
 */
void memory_get_row_counts_set_hook_for_test(void (*hook)(void));

/**
 * Test-only: invoke @p hook when a dashboard or cron-poll SQL entry runs.
 * Pass NULL to clear. Used to assert those callers hold agent_lock()
 * (SQLite is SQLITE_THREADSAFE=0).
 *
 * Example: memory_sqlite_entry_set_hook_for_test(probe); session_list(ids, 8);
 */
void memory_sqlite_entry_set_hook_for_test(void (*hook)(void));

/**
 * List session IDs from the database.
 *
 * @param session_ids_out Array of pointers to receive session IDs; caller must free each.
 * @param max_count       Maximum number of session IDs to return.
 * @return Number of sessions returned, or -1 on error.
 */
int session_list(char **session_ids_out, int max_count);

#define WEBCHAT_PENDING_LIMIT 64

enum { WEBCHAT_ACCEPT_CONFLICT = 1, WEBCHAT_ACCEPT_FULL = 2 };

/** Accept a WebChat turn. Return 0, WEBCHAT_ACCEPT_CONFLICT, WEBCHAT_ACCEPT_FULL, or -1. */
int webchat_store_accept(const char *session, const char *request, const char *text);

/** Claim the next WebChat turn. Return 1 when claimed, 0 when empty, or -1 on error. */
int webchat_store_claim(int64_t *seq, char *session, size_t session_size, char *text, size_t text_size);

enum { WEBCHAT_FINISH_NOT_RUNNING = 1 };

/** Save the reply for @p seq. Return 0, WEBCHAT_FINISH_NOT_RUNNING, or -1 on error. */
int webchat_store_finish(int64_t seq, const char *reply);

/** Finish interrupted turns. Call once after the gateway binds its listen socket. */
int webchat_store_recover(void);

/** Return 1 if the WebChat transcript contains a turn, 0 if empty, or -1 on error. */
int webchat_store_has_history(const char *session);

enum { WEBCHAT_DELETE_NOT_FOUND = 1, WEBCHAT_DELETE_BUSY = 2 };

/**
 * Delete the model context and transcript in one transaction.
 * Return 0 on success, WEBCHAT_DELETE_NOT_FOUND, WEBCHAT_DELETE_BUSY, or -1 on error.
 * Hold the agent lock when you call this function.
 */
int webchat_store_delete(const char *session);

/**
 * Read one page of WebChat history as JSON. @p after is the last completed turn's sequence.
 * Return 0 on success or -1 if the page cannot be read.
 */
int webchat_store_history(const char *session, int64_t after, char *out, size_t size);

/**
 * Get a value from config_kv by key.
 *
 * @param key      Key to look up.
 * @param value_out Output buffer for the value.
 * @param max_len   Size of value_out buffer.
 * @return 0 on success, -1 if not found or error.
 */
int config_kv_get(const char *key, char *value_out, size_t max_len);

/**
 * Set (upsert) a value in config_kv.
 *
 * @param key   Key.
 * @param value Value to store (must not be NULL).
 * @return 0 on success, non-zero on error.
 */
int config_kv_set(const char *key, const char *value);

/** Max bytes accepted for cron schedule/message TEXT (create and read). */
#define CRON_JOB_TEXT_MAX (32 * 1024)

/**
 * Row from cron_jobs table for list/get operations.
 *
 * schedule and message are heap copies of the SQLite TEXT columns. The
 * caller must cron_job_row_free() each filled row. Example:
 *   cron_job_row_t row;
 *   memset(&row, 0, sizeof(row));
 *   if (cron_job_get_next_due(now, &row) == 1)
 *       cron_job_row_free(&row);
 */
typedef struct cron_job_row {
	char id[128]; /* stored ids must fit with a trailing NUL (127 chars) */
	char *schedule;
	char *message;
	char channel[64];
	char recipient[64];
	int channel_truncated;
	int recipient_truncated;
	long long next_run;
	int enabled;
} cron_job_row_t;

/**
 * Free heap fields on a cron job row. Safe on NULL, zeroed, or already-freed rows.
 *
 * @param row Row to release (may be NULL).
 */
void cron_job_row_free(cron_job_row_t *row);

/**
 * Create a cron job.
 *
 * @return 0 on success, non-zero on error.
 */
int cron_job_create(const char *id, const char *schedule, const char *message,
                   const char *channel, const char *recipient, long long next_run, int enabled);

/**
 * Delete a cron job by id.
 *
 * @return 0 on success, non-zero on error.
 */
int cron_job_delete(const char *id);

/**
 * Toggle enabled flag (0 <-> 1).
 *
 * @return 0 on success, non-zero on error.
 */
int cron_job_toggle(const char *id);

/** Disable the stored job. Returns 0 if the update succeeds. */
int cron_job_disable(const char *id);

/**
 * Update next_run for a job.
 *
 * @return 0 on success, non-zero on error.
 */
int cron_job_update_next_run(const char *id, long long next_run);

/**
 * Key of a due cron job. No heap fields. Example:
 *   cron_due_key_t keys[8];
 *   int n = cron_job_list_due(now, NULL, keys, 8);
 */
typedef struct cron_due_key {
	char id[128];
	long long next_run;
	char channel[sizeof(((cron_job_row_t *)0)->channel)];
	char recipient[sizeof(((cron_job_row_t *)0)->recipient)];
	int channel_truncated;
	int recipient_truncated;
} cron_due_key_t;

/**
 * List enabled jobs with next_run <= now, ordered by next_run then id.
 *
 * @param after     Optional last key from the previous page.
 * @param out       Array to fill (caller-allocated).
 * @param max_count Maximum keys to return.
 * @return Number of keys written, or -1 on error.
 */
int cron_job_list_due(long long now, const cron_due_key_t *after,
		      cron_due_key_t *out, int max_count);

/**
 * List cron jobs into output array.
 *
 * Ties on next_run are ordered by id ascending, matching the due poller.
 *
 * @param out       Array to fill (caller-allocated). Heap fields are owned
 *                  by the caller on success; on -1, no row is owned.
 * @param max_count Maximum jobs to return.
 * @return Number of jobs written, or -1 on error.
 */
int cron_job_list(cron_job_row_t *out, int max_count);

/** List job previews after an exclusive ID, in ID order. Free each returned row. */
int cron_job_list_previews(const char *after, cron_job_row_t *out, int max_count);

/**
 * Get the next due job (next_run <= now, enabled).
 *
 * Ties on next_run are ordered by id ascending.
 *
 * @param now Current Unix timestamp.
 * @param out Filled with job data if found. Caller must cron_job_row_free().
 * @return 1 if found, 0 if none, -1 on error.
 */
int cron_job_get_next_due(long long now, cron_job_row_t *out);

/**
 * Get the next due job after a (next_run, id) cursor.
 *
 * Uses the same order as cron_job_get_next_due(). Example:
 *   if (cron_job_get_next_due_after(now, row.next_run, row.id, &next) == 1)
 *       cron_job_row_free(&next);
 *
 * @param now       Current Unix timestamp.
 * @param after_run next_run of the last row already visited.
 * @param after_id  Id of the last row already visited (must be non-empty).
 * @param out       Filled with job data if found. Caller must cron_job_row_free().
 * @return 1 if found, 0 if none, -1 on error.
 */
int cron_job_get_next_due_after(long long now, long long after_run, const char *after_id,
				cron_job_row_t *out);

/**
 * Load a cron job by id.
 *
 * @param id  Job id.
 * @param out Filled with job data if found. Caller must cron_job_row_free().
 * @return 1 if found, 0 if missing, -1 on error.
 */
int cron_job_get_by_id(const char *id, cron_job_row_t *out);

/**
 * Release resources and close the database. Safe to call multiple times.
 */
void memory_cleanup(void);

/**
 * SQLite row counts for ASAP @c state.query (sessions, memories, cron_jobs).
 * Any of @p sessions_out, @p memories_out, @p cron_jobs_out may be NULL to skip.
 *
 * @return 0 on success, -1 if the database is not open or a query fails.
 */
int memory_get_row_counts(int *sessions_out, int *memories_out, int *cron_jobs_out);

#ifdef __cplusplus
}
#endif

#endif /* SHELLCLAW_MEMORY_H */
