#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>

#include "include/archivemanager.h"
#include "include/config.h"
#include "include/sqlite3.h"
#include "include/logutil.h"
#include "include/spaceutil.h"
#include "include/errorcodes.h"

#define ARCHIVE_SCHEMA "arc"
#define ARCHIVE_BUSY_TIMEOUT_MS 5000
#define ARCHIVE_PURGE_CHUNK 500
#define ARCHIVE_PURGE_INTERVAL_SEC 3600
#define ARCHIVE_PURGE_START_DELAY_SEC 60
#define ARCHIVE_PURGE_MAX_WAIT_SEC 300
#define ARCHIVE_MIN_FREE_SPACE_MB 50
#define SECONDS_IN_DAY 86400L
#define STRINGIFY_ARCHIVE_HELPER(x) #x
#define STRINGIFY_ARCHIVE(x) STRINGIFY_ARCHIVE_HELPER(x)

extern struct applicationConfig appConfig;
extern struct applicationData appData;
extern volatile __sig_atomic_t shutdown_requested;

/*
 * Dedicated connection: main = trxdata-pml3.db, arc = trxarchive-pml3.db.
 * It is kept separate from the shared sqlite3Db so that the BEGIN/COMMIT of the
 * archive move can never swallow (or roll back) rows written by other threads.
 */
static sqlite3 *archiveConn = NULL;
static pthread_mutex_t archiveLock = PTHREAD_MUTEX_INITIALIZER;

// Column list of Transactions, used for the copy so schema additions are carried over
static char *copyColumnList = NULL;

/*
 * Lock the archive with thread cancellation disabled, so a pthread_cancel at
 * shutdown can never leave the mutex held or a SQL transaction half done.
 */
static void archiveLockAcquire(int *oldCancelState)
{
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, oldCancelState);
    pthread_mutex_lock(&archiveLock);
}

static void archiveLockRelease(int oldCancelState)
{
    pthread_mutex_unlock(&archiveLock);
    pthread_setcancelstate(oldCancelState, NULL);
}

static int execSql(const char *sql)
{
    char *errMsg = NULL;
    int rc = sqlite3_exec(archiveConn, sql, NULL, NULL, &errMsg);
    if (rc != SQLITE_OK)
    {
        logErrorEx("Archive", "Db", "SQL failed (%d) : %s : %s", rc, sql, errMsg ? errMsg : "");
        sqlite3_free(errMsg);
    }
    return rc;
}

bool isValidTxnExpiry(int days)
{
    return days >= TXN_EXPIRY_MIN_DAYS && days <= TXN_EXPIRY_MAX_DAYS;
}

static bool archiveColumnExists(const char *columnName)
{
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT 1 FROM pragma_table_info('" ARCHIVE_TABLE "', '" ARCHIVE_SCHEMA "') WHERE name = ?";
    if (sqlite3_prepare_v2(archiveConn, sql, -1, &stmt, NULL) != SQLITE_OK)
        return false;

    sqlite3_bind_text(stmt, 1, columnName, -1, SQLITE_STATIC);
    bool exists = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return exists;
}

static int addArchiveColumn(const char *columnName, const char *columnDefinition)
{
    if (archiveColumnExists(columnName))
        return SQLITE_OK;

    char sql[256];
    snprintf(sql, sizeof(sql), "ALTER TABLE " ARCHIVE_SCHEMA "." ARCHIVE_TABLE " ADD COLUMN \"%s\" %s;",
             columnName, columnDefinition);
    logInfoEx("Archive", "Db", "Adding column %s to archive table", columnName);
    return execSql(sql);
}

/**
 * Bring the archive table in line with Transactions and build the copy column list
 **/
static int syncArchiveColumns()
{
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name, type FROM pragma_table_info('Transactions', 'main') ORDER BY cid";
    if (sqlite3_prepare_v2(archiveConn, sql, -1, &stmt, NULL) != SQLITE_OK)
    {
        logErrorEx("Archive", "Db", "Failed to read Transactions columns : %s", sqlite3_errmsg(archiveConn));
        return -1;
    }

    size_t capacity = 4096, length = 0;
    char *list = malloc(capacity);
    if (list == NULL)
    {
        sqlite3_finalize(stmt);
        return -1;
    }
    list[0] = '\0';

    int rc = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const char *name = (const char *)sqlite3_column_text(stmt, 0);
        const char *type = (const char *)sqlite3_column_text(stmt, 1);
        if (name == NULL)
            continue;

        if (addArchiveColumn(name, type ? type : "") != SQLITE_OK)
        {
            rc = -1;
            break;
        }

        size_t needed = length + strlen(name) + 4;
        if (needed >= capacity)
        {
            capacity = needed * 2;
            char *grown = realloc(list, capacity);
            if (grown == NULL)
            {
                rc = -1;
                break;
            }
            list = grown;
        }
        length += snprintf(list + length, capacity - length, "%s\"%s\"", length == 0 ? "" : ",", name);
    }
    sqlite3_finalize(stmt);

    if (rc != 0 || length == 0)
    {
        free(list);
        return -1;
    }

    free(copyColumnList);
    copyColumnList = list;
    return 0;
}

static long archiveFileSize(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    return (long)st.st_size;
}

int initArchiveDb()
{
    int cancelState;
    archiveLockAcquire(&cancelState);

    if (archiveConn != NULL)
    {
        archiveLockRelease(cancelState);
        return 0;
    }

    logInfoEx("Archive", "Db", "Initializing archive db %s (sqlite threadsafe : %d)", ARCHIVE_DB_FILE, sqlite3_threadsafe());

    if (sqlite3_open_v2("trxdata-pml3.db", &archiveConn,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL) != SQLITE_OK)
    {
        logErrorEx("Archive", "Db", "Failed to open transaction db for archive : %s", sqlite3_errmsg(archiveConn));
        goto fail;
    }

    sqlite3_busy_timeout(archiveConn, ARCHIVE_BUSY_TIMEOUT_MS);

    if (execSql("ATTACH DATABASE '" ARCHIVE_DB_FILE "' AS " ARCHIVE_SCHEMA ";") != SQLITE_OK)
        goto fail;

    // Only takes effect on a new (empty) archive file; lets the purge give space back without a full VACUUM
    execSql("PRAGMA " ARCHIVE_SCHEMA ".auto_vacuum = INCREMENTAL;");

    // Same columns as Transactions (no constraints); missing columns are added by syncArchiveColumns
    if (execSql("CREATE TABLE IF NOT EXISTS " ARCHIVE_SCHEMA "." ARCHIVE_TABLE
                " AS SELECT * FROM main.Transactions WHERE 0;") != SQLITE_OK)
        goto fail;

    if (syncArchiveColumns() != 0)
        goto fail;

    if (addArchiveColumn("AckEpoch", "INTEGER NOT NULL DEFAULT 0") != SQLITE_OK ||
        addArchiveColumn("IsOnline", "INTEGER NOT NULL DEFAULT 0") != SQLITE_OK)
        goto fail;

    if (execSql("CREATE UNIQUE INDEX IF NOT EXISTS " ARCHIVE_SCHEMA ".Arc_txn_id_idx ON " ARCHIVE_TABLE "(TransactionId);") != SQLITE_OK ||
        execSql("CREATE INDEX IF NOT EXISTS " ARCHIVE_SCHEMA ".Arc_ack_idx ON " ARCHIVE_TABLE "(IsOnline, AckEpoch);") != SQLITE_OK)
        goto fail;

    // Other processes read / update this db, the file is created with the process umask
    if (chmod(ARCHIVE_DB_FILE, 0666) != 0)
        logWarnEx("Archive", "Db", "Failed to set permission on %s", ARCHIVE_DB_FILE);

    logInfoEx("Archive", "Db", "Archive db ready, size : %ld bytes, online expiry : %d days, offline expiry : %d days",
              archiveFileSize(ARCHIVE_DB_FILE), appConfig.onlineTxnsExpiry, appConfig.offlineTxnsExpiry);

    archiveLockRelease(cancelState);
    return 0;

fail:
    if (archiveConn != NULL)
    {
        sqlite3_close(archiveConn);
        archiveConn = NULL;
    }
    archiveLockRelease(cancelState);
    return -1;
}

void closeArchiveDb()
{
    // trylock: never block shutdown; an open connection is released by the OS on exit
    if (pthread_mutex_trylock(&archiveLock) != 0)
    {
        logWarnEx("Archive", "Db", "Archive db busy at shutdown, not closed explicitly");
        return;
    }
    if (archiveConn != NULL)
    {
        sqlite3_close(archiveConn);
        archiveConn = NULL;
    }
    free(copyColumnList);
    copyColumnList = NULL;
    pthread_mutex_unlock(&archiveLock);
}

int archiveAcknowledgedTransactions(const FetchTrxId *trxIds, int count)
{
    if (count <= 0)
        return 0;

    // Retry the init if it failed at start-up (e.g. db locked by another process)
    if (archiveConn == NULL && initArchiveDb() != 0)
    {
        logErrorEx("Archive", "Ack", "Archive db not available, acknowledged records are kept in the main db");
        return ERR_ARCHIVE_FAILED;
    }

    int cancelState;
    archiveLockAcquire(&cancelState);

    if (archiveConn == NULL || copyColumnList == NULL)
    {
        archiveLockRelease(cancelState);
        return ERR_ARCHIVE_FAILED;
    }

    int onlineExpiry = appConfig.onlineTxnsExpiry;
    int offlineExpiry = appConfig.offlineTxnsExpiry;
    sqlite3_int64 ackEpoch = (sqlite3_int64)time(NULL);

    // Copy only when the expiry for the row's type is > 0; with 0 the row is just deleted
    size_t insertLen = strlen(copyColumnList) * 2 + 512;
    char *insertSql = malloc(insertLen);
    if (insertSql == NULL)
    {
        archiveLockRelease(cancelState);
        return ERR_ARCHIVE_FAILED;
    }
    snprintf(insertSql, insertLen,
             "INSERT OR IGNORE INTO " ARCHIVE_SCHEMA "." ARCHIVE_TABLE " (%s, AckEpoch, IsOnline) "
             "SELECT %s, ?1, (TrxBin != '00') FROM main.Transactions "
             "WHERE TransactionId = ?2 AND IFNULL(ReversalStatus, '') != 'Pending' "
             "AND ((TrxBin != '00' AND ?3 > 0) OR (TrxBin = '00' AND ?4 > 0))",
             copyColumnList, copyColumnList);

    // Guard again at delete time: a reversal may have been marked pending after the fetch
    const char *deleteSql = "DELETE FROM main.Transactions WHERE TransactionId = ?1 "
                            "AND IFNULL(ReversalStatus, '') != 'Pending'";

    sqlite3_stmt *insertStmt = NULL;
    sqlite3_stmt *deleteStmt = NULL;
    int result = 0;
    int archived = 0, deleted = 0;

    if (sqlite3_prepare_v2(archiveConn, insertSql, -1, &insertStmt, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(archiveConn, deleteSql, -1, &deleteStmt, NULL) != SQLITE_OK)
    {
        logErrorEx("Archive", "Ack", "Failed to prepare archive statements : %s", sqlite3_errmsg(archiveConn));
        result = ERR_SQL_STATEMENT_PREPARE_FAILED;
        goto done;
    }

    if (execSql("BEGIN IMMEDIATE;") != SQLITE_OK)
    {
        result = ERR_ARCHIVE_FAILED;
        goto done;
    }

    for (int i = 0; i < count; i++)
    {
        const char *trxId = trxIds[i].trxId;

        sqlite3_reset(insertStmt);
        sqlite3_bind_int64(insertStmt, 1, ackEpoch);
        sqlite3_bind_text(insertStmt, 2, trxId, -1, SQLITE_STATIC);
        sqlite3_bind_int(insertStmt, 3, onlineExpiry);
        sqlite3_bind_int(insertStmt, 4, offlineExpiry);
        if (sqlite3_step(insertStmt) != SQLITE_DONE)
        {
            logErrorEx("Archive", "Ack", "Failed to archive record %s : %s", trxId, sqlite3_errmsg(archiveConn));
            result = ERR_ARCHIVE_FAILED;
            break;
        }
        int inserted = sqlite3_changes(archiveConn);
        archived += inserted;

        sqlite3_reset(deleteStmt);
        sqlite3_bind_text(deleteStmt, 1, trxId, -1, SQLITE_STATIC);
        if (sqlite3_step(deleteStmt) != SQLITE_DONE)
        {
            logErrorEx("Archive", "Ack", "Failed to delete record %s : %s", trxId, sqlite3_errmsg(archiveConn));
            result = ERR_SQL_DELETE_FAILED;
            break;
        }

        if (sqlite3_changes(archiveConn) == 0)
            logWarnEx("Archive", "Ack", "Record %s not removed (reversal pending or already removed)", trxId);
        else
        {
            deleted++;
            logDataEx("Archive", "Ack", "Record %s %s", trxId, inserted ? "moved to archive" : "deleted (expiry 0)");
        }
    }

    if (result == 0 && execSql("COMMIT;") != SQLITE_OK)
        result = ERR_ARCHIVE_FAILED;

    if (result != 0)
    {
        execSql("ROLLBACK;");
        logErrorEx("Archive", "Ack", "Archive of acknowledged records rolled back, records stay in the main db");
    }
    else
    {
        logInfoEx("Archive", "Ack", "Acknowledged records : %d, removed from main db : %d, archived : %d",
                  count, deleted, archived);
    }

done:
    sqlite3_finalize(insertStmt);
    sqlite3_finalize(deleteStmt);
    free(insertSql);
    archiveLockRelease(cancelState);
    return result;
}

/**
 * Delete one chunk from the archive. Returns the rows deleted, or -1 on error.
 * isOnline < 0 means any type, oldest first (used by the disk-space guard).
 **/
static int purgeChunk(int isOnline, sqlite3_int64 cutoffEpoch)
{
    const char *sqlByType = "DELETE FROM " ARCHIVE_SCHEMA "." ARCHIVE_TABLE " WHERE rowid IN ("
                            "SELECT rowid FROM " ARCHIVE_SCHEMA "." ARCHIVE_TABLE
                            " WHERE IsOnline = ?1 AND AckEpoch <= ?2 LIMIT " STRINGIFY_ARCHIVE(ARCHIVE_PURGE_CHUNK) ")";
    const char *sqlOldest = "DELETE FROM " ARCHIVE_SCHEMA "." ARCHIVE_TABLE " WHERE rowid IN ("
                            "SELECT rowid FROM " ARCHIVE_SCHEMA "." ARCHIVE_TABLE
                            " ORDER BY AckEpoch ASC LIMIT " STRINGIFY_ARCHIVE(ARCHIVE_PURGE_CHUNK) ")";

    int cancelState;
    archiveLockAcquire(&cancelState);
    if (archiveConn == NULL)
    {
        archiveLockRelease(cancelState);
        return -1;
    }

    sqlite3_stmt *stmt = NULL;
    int deleted = -1;
    if (sqlite3_prepare_v2(archiveConn, isOnline < 0 ? sqlOldest : sqlByType, -1, &stmt, NULL) == SQLITE_OK)
    {
        if (isOnline >= 0)
        {
            sqlite3_bind_int(stmt, 1, isOnline);
            sqlite3_bind_int64(stmt, 2, cutoffEpoch);
        }
        if (sqlite3_step(stmt) == SQLITE_DONE)
            deleted = sqlite3_changes(archiveConn);
        else
            logErrorEx("Archive", "Purge", "Purge failed : %s", sqlite3_errmsg(archiveConn));
    }
    else
    {
        logErrorEx("Archive", "Purge", "Failed to prepare purge : %s", sqlite3_errmsg(archiveConn));
    }
    sqlite3_finalize(stmt);
    archiveLockRelease(cancelState);
    return deleted;
}

static void incrementalVacuum()
{
    int cancelState;
    archiveLockAcquire(&cancelState);
    if (archiveConn != NULL)
        execSql("PRAGMA " ARCHIVE_SCHEMA ".incremental_vacuum;");
    archiveLockRelease(cancelState);
}

static int purgeExpired(int isOnline, int expiryDays)
{
    sqlite3_int64 cutoff = (sqlite3_int64)time(NULL) - (sqlite3_int64)expiryDays * SECONDS_IN_DAY;
    int total = 0;

    while (!shutdown_requested)
    {
        int deleted = purgeChunk(isOnline, cutoff);
        if (deleted <= 0)
            break;
        total += deleted;
        usleep(200 * 1000); // let fetch_ack / other processes in between chunks
    }
    return total;
}

static unsigned long freeSpaceMb()
{
    DiskSpace ds = getDiskSpace(".");
    return ds.available_space / (1024UL * 1024UL);
}

static void runArchivePurge()
{
    long sizeBefore = archiveFileSize(ARCHIVE_DB_FILE);

    int onlinePurged = purgeExpired(1, appConfig.onlineTxnsExpiry);
    int offlinePurged = purgeExpired(0, appConfig.offlineTxnsExpiry);

    if (onlinePurged + offlinePurged > 0)
        incrementalVacuum();

    // Disk-space guard: remove the oldest archived rows early, never the main db
    int guardPurged = 0;
    while (!shutdown_requested && freeSpaceMb() < ARCHIVE_MIN_FREE_SPACE_MB)
    {
        int deleted = purgeChunk(-1, 0);
        if (deleted <= 0)
            break;
        guardPurged += deleted;
        incrementalVacuum();
    }
    if (guardPurged > 0)
        logWarnEx("Archive", "Purge", "Low disk space (< %d MB) : purged %d oldest archived records before expiry",
                  ARCHIVE_MIN_FREE_SPACE_MB, guardPurged);

    logInfoEx("Archive", "Purge", "Purged online : %d, offline : %d, archive size : %ld -> %ld bytes, free space : %lu MB",
              onlinePurged, offlinePurged, sizeBefore, archiveFileSize(ARCHIVE_DB_FILE), freeSpaceMb());
}

static bool isCardBusy()
{
    return appData.status == APP_STATUS_CARD_PRESENTED ||
           appData.status == APP_STATUS_ABT_CARD_PRSENTED ||
           appData.status == APP_STATUS_RECALC_MAC;
}

// Returns false when shutdown was requested during the sleep
static bool sleepSeconds(int seconds)
{
    for (int i = 0; i < seconds; i++)
    {
        if (shutdown_requested)
            return false;
        sleep(1);
    }
    return !shutdown_requested;
}

void *houseKeepingArchiveTransactions()
{
    logInfoEx("Archive", "Purge", "Archive house keeping thread started");

    if (!sleepSeconds(ARCHIVE_PURGE_START_DELAY_SEC))
        return NULL;

    while (!shutdown_requested)
    {
        if (archiveConn == NULL && initArchiveDb() != 0)
        {
            logErrorEx("Archive", "Purge", "Archive db not available, purge skipped");
        }
        else
        {
            // Wait for an ongoing card / mac recalc to finish, but never skip the run for ever
            int waited = 0;
            while (isCardBusy() && waited < ARCHIVE_PURGE_MAX_WAIT_SEC && sleepSeconds(1))
                waited++;

            if (!shutdown_requested)
                runArchivePurge();
        }

        if (!sleepSeconds(ARCHIVE_PURGE_INTERVAL_SEC))
            break;
    }

    logInfoEx("Archive", "Purge", "Shutting down archive house keeping thread");
    return NULL;
}
