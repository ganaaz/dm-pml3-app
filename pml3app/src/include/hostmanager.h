#ifndef HOSTMANAGER_H
#define HOSTMANAGER_H

#include "dboperations.h"
#include "../ISO/ISO8583_interface.h"

/**
 * Initialize the static data for the host communication
 **/
int initializeHostStaticData();

/**
 * Initiate the offline transaction from thread
 **/
// void handleHostOfflineTransactions(size_t timer_id, void * user_data);
void *handleHostOfflineTransactions();

/**
 * To verify whether we need to do reversal and do it
 */
void verifyAndDoReversal();

/**
 * Start the reversal process with sleep time
 */
void *startReversalThread();

/**
 * Get the  host error as string
 **/
const char *getHostErrorString(ISO8583_ERROR_CODES errorCode);

/**
 * Process the host offline transaction with host
 **/
TransactionTable processHostOfflineTxn(TransactionTable trxData);

void performHostBalanceUpdate(struct transactionData trxData, long batchCounter,
                              uint8_t *response, size_t *response_len);

void doBalanceUpdateHostResponseInDb(BALANCE_UPDATE_RESPONSE bal_update_resp,
                                     const char *transactionId, int hostResult, bool requestSent);

void performHostServiceCreate(struct transactionData trxData, long batchCounter,
                              uint8_t *response, size_t *response_len);

void doServiceCreateUpdateHostResponseInDb(SERVICE_CREATE_RESPONSE service_create_resp,
                                           const char *transactionId, int hostResult);

void performHostMoneyAdd(struct transactionData trxData, long batchCounter,
                         uint8_t *response, size_t *response_len);

/**
 * Update the money add txn host response in db
 **/
void doMoneyAddHostResponseInDb(MONEY_ADD_RESPONSE money_add_resp,
                                const char *transactionId, int hostResult, bool requestSent);

void performReversal(const char *transactionId, bool isTimeOut, const char *responseCode);

/**
 * Push every pending reversal to the host (blocking).
 * Returns true when no reversal is pending anymore.
 **/
bool pushPendingReversals();

/**
 * Ask the reversal thread to run now instead of waiting for its interval (non blocking)
 **/
void requestImmediateReversal();

///// old codes

/**
 * Process the balance update response received
 **/
// void doBalanceUpdateHostResponseInDb(BALANCE_UPDATE_RESPONSE bal_update_resp,
//                 const char* transactionId, int hostResult);

/**
 * Invoke the reversal
 **/
// void performReversal(const char* transactionId, bool isTimeOut, const char* responseCode);

#endif