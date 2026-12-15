#ifndef ARCHIVEMANAGER_H_
#define ARCHIVEMANAGER_H_

#include <stdbool.h>

#include "dboperations.h"

/**
 * Archive of acknowledged (fetch_ack) transactions.
 *
 * On fetch_ack the acknowledged rows are moved from Transactions (trxdata-pml3.db)
 * to ArchivedTransactions (trxarchive-pml3.db) in one atomic SQL transaction.
 * An hourly job purges archived rows older than onlineTxnsExpiry /
 * offlineTxnsExpiry days. An expiry of 0 keeps the old behaviour: the row is
 * deleted on ack without being archived.
 **/

#define ARCHIVE_DB_FILE "trxarchive-pml3.db"
#define ARCHIVE_TABLE "ArchivedTransactions"

#define TXN_EXPIRY_DEFAULT_DAYS 3
#define TXN_EXPIRY_MIN_DAYS 0
#define TXN_EXPIRY_MAX_DAYS 15

/**
 * Open the archive connection, create / migrate the archive table.
 * Must be called after initTransactionTable().
 * Returns 0 on success.
 **/
int initArchiveDb();

/**
 * Close the archive connection (on shutdown)
 **/
void closeArchiveDb();

/**
 * Move (or delete, when the expiry for its type is 0) each acknowledged
 * transaction atomically. Rows with a pending reversal are left untouched.
 * Returns 0 on success, otherwise an ERR_* code and nothing is changed.
 **/
int archiveAcknowledgedTransactions(const FetchTrxId *trxIds, int count);

/**
 * Hourly purge thread for the archive db
 **/
void *houseKeepingArchiveTransactions();

/**
 * Check that an expiry value is inside the allowed range
 **/
bool isValidTxnExpiry(int days);

#endif
