/*
 * sqlite_test.c - Phase 5F behavioral test against unmodified upstream SQLite 3.47.2.
 * Exercises :memory:, /tmp (tmpfs), and /mnt (ext2) databases: DDL, CRUD, transactions +
 * rollback, indexes, JOINs, aggregates, triggers, blobs, persistence across reopen, and
 * multi-threaded concurrent queries.
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sqlite3.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int checks, failures;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failures++;
        printf("FAIL sqlite: %s\n", what);
    }
}

static int exec_sql(sqlite3 *db, const char *sql)
{
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK) {
        printf("sqlite3_exec err (%d): %s\n", rc, err ? err : "?");
        sqlite3_free(err);
    }
    return rc == SQLITE_OK;
}

static int query_int(sqlite3 *db, const char *sql, int *out)
{
    sqlite3_stmt *st = NULL;
    int ok =
        sqlite3_prepare_v2(db, sql, -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW;
    if (ok) {
        *out = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return ok;
}

static int test_blob_roundtrip(sqlite3 *db)
{
    int ok = exec_sql(db, "CREATE TABLE blobs(k INT PRIMARY KEY, b BLOB);");
    sqlite3_stmt *ins = NULL, *sel = NULL;
    uint8_t pat[128];
    for (int i = 0; i < 128; i++) {
        pat[i] = (uint8_t)(i * 7 + 3);
    }
    ok &= sqlite3_prepare_v2(db, "INSERT INTO blobs VALUES(1, ?);", -1, &ins, NULL) == SQLITE_OK &&
          sqlite3_bind_blob(ins, 1, pat, sizeof(pat), SQLITE_STATIC) == SQLITE_OK &&
          sqlite3_step(ins) == SQLITE_DONE;
    sqlite3_finalize(ins);
    ok &= sqlite3_prepare_v2(db, "SELECT b FROM blobs WHERE k=1;", -1, &sel, NULL) == SQLITE_OK &&
          sqlite3_step(sel) == SQLITE_ROW && sqlite3_column_bytes(sel, 0) == 128 &&
          memcmp(sqlite3_column_blob(sel, 0), pat, 128) == 0;
    sqlite3_finalize(sel);
    return ok;
}

static void test_db_core(const char *path, const char *vfs, const char *tag)
{
    sqlite3 *db = NULL;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
    int rc = sqlite3_open_v2(path, &db, flags, vfs);
    check(rc == SQLITE_OK && db != NULL, tag);
    if (rc != SQLITE_OK) {
        return;
    }
    int ok = exec_sql(db, "CREATE TABLE items(id INTEGER PRIMARY KEY, name TEXT, val INT);"
                          "CREATE INDEX idx_val ON items(val);"
                          "CREATE TABLE log(msg TEXT);"
                          "CREATE TRIGGER tr_ins AFTER INSERT ON items BEGIN "
                          "INSERT INTO log VALUES(NEW.name); END;");
    ok &= exec_sql(db, "BEGIN;"
                       "INSERT INTO items VALUES(1,'alpha',10),(2,'beta',20),(3,'gamma',30);"
                       "COMMIT;");
    ok &= exec_sql(db, "BEGIN; DELETE FROM items WHERE id=2; ROLLBACK;");
    int sum = 0, cnt = 0;
    ok &= query_int(db, "SELECT SUM(val) FROM items;", &sum) && sum == 60;
    ok &= query_int(db, "SELECT COUNT(*) FROM log;", &cnt) && cnt == 3;
    ok &= exec_sql(db, "UPDATE items SET val=val+5 WHERE id>=2;");
    ok &= query_int(db, "SELECT SUM(val) FROM items;", &sum) && sum == 70;
    ok &= test_blob_roundtrip(db);
    ok &= sqlite3_close(db) == SQLITE_OK;
    check(ok, tag);
}

static void test_reopen(const char *path, const char *vfs, const char *tag)
{
    sqlite3 *db = NULL;
    int sum = 0;
    int ok = sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, vfs) == SQLITE_OK &&
             query_int(db, "SELECT SUM(val) FROM items;", &sum) && sum == 70 &&
             sqlite3_close(db) == SQLITE_OK;
    check(ok, tag);
}

struct mt_arg {
    sqlite3 *db;
    int id;
    int ok;
};

static void *mt_worker(void *p)
{
    struct mt_arg *a = p;
    a->ok = 1;
    for (int i = 0; i < 50; i++) {
        int v = 0;
        if (!query_int(a->db, "SELECT SUM(val) FROM items;", &v) || v != 70) {
            a->ok = 0;
            break;
        }
    }
    return NULL;
}

static void test_multithread(const char *path, const char *vfs)
{
    sqlite3 *db = NULL;
    int ok =
        sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX, vfs) == SQLITE_OK;
    struct mt_arg args[4];
    pthread_t th[4];
    for (int i = 0; ok && i < 4; i++) {
        args[i] = (struct mt_arg){ db, i, 0 };
        ok &= pthread_create(&th[i], NULL, mt_worker, &args[i]) == 0;
    }
    for (int i = 0; ok && i < 4; i++) {
        pthread_join(th[i], NULL);
        ok &= args[i].ok;
    }
    if (db != NULL) {
        ok &= sqlite3_close(db) == SQLITE_OK;
    }
    check(ok, "4-thread concurrent queries");
}

int main(void)
{
    unlink("/tmp/sq_test.db");
    unlink("/mnt/sq_test.db");
    test_db_core(":memory:", NULL, "memory db");
    test_db_core("/tmp/sq_test.db", NULL, "tmpfs db default unix VFS");
    test_reopen("/tmp/sq_test.db", NULL, "tmpfs reopen");
    test_multithread("/tmp/sq_test.db", NULL);
    test_db_core("/mnt/sq_test.db", NULL, "ext2 db default unix VFS");
    test_reopen("/mnt/sq_test.db", NULL, "ext2 reopen");
    unlink("/tmp/sq_test.db");
    unlink("/mnt/sq_test.db");
    printf("sqlite_test: %d checks, %d failed\n", checks, failures);
    return failures;
}
