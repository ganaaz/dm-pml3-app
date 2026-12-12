#include <unistd.h>
#include <string.h>
#include <pthread.h>
#include <openssl/hmac.h>

#include <libpay/tlv.h>

#include "include/hostmanager.h"
#include "include/config.h"
#include "include/commonutil.h"
#include "include/logutil.h"
#include "include/dboperations.h"
#include "include/appcodes.h"
#include "http-parser/http_util.h"
#include "include/responsemanager.h"
#include "ISO/ISO8583_interface.h"
#include "ISO/log.h"
#include "ISO/utils.h"

#define HMAC_HEX_SIZE (EVP_MAX_MD_SIZE * 2 + 1)

extern struct applicationConfig appConfig;
extern struct transactionData currentTxnData;
extern struct applicationData appData;
extern _Atomic int activePendingTxnCount;
extern _Atomic enum device_status DEVICE_STATUS;
extern volatile __sig_atomic_t shutdown_requested;

extern char currentTrxType[100];
extern char lastPanDigit[10];

bool isOfflineTrxOngoing = false;

/**
 * Host lock: serializes every online exchange that can create or send a reversal
 * (balance update, money add, service create, reversal). It is held for the whole
 * "mark reversal pending -> send -> store result" sequence, so the reversal thread
 * can never pick up (and reverse) a transaction that is still waiting for the host.
 * Recursive, because the money add / card failure flows call performReversal while holding it.
 **/
static pthread_mutex_t hostLock;
static pthread_once_t hostLockOnce = PTHREAD_ONCE_INIT;

/* Set by the command thread to make the reversal thread run now instead of waiting for its interval */
static _Atomic int reversalRunRequested = 0;

/* Upper bound of distinct pending reversals pushed in one go */
#define MAX_REVERSALS_PER_PUSH 10

static void initHostLock(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&hostLock, &attr);
    pthread_mutexattr_destroy(&attr);
}

static void lockHost(void)
{
    pthread_once(&hostLockOnce, initHostLock);
    pthread_mutex_lock(&hostLock);
}

static void unlockHost(void)
{
    pthread_mutex_unlock(&hostLock);
}

/**
 * Ask the reversal thread to run immediately (non blocking)
 **/
void requestImmediateReversal()
{
    reversalRunRequested = 1;
}

/**
 * Push every pending reversal to the host.
 * Returns true when no reversal is pending anymore, false if one could not be cleared.
 **/
bool pushPendingReversals()
{
    lockHost();

    bool cleared = false;
    char lastTransactionId[38] = {0};
    int attempt = 0;

    for (attempt = 0; attempt < MAX_REVERSALS_PER_PUSH; attempt++)
    {
        char transactionId[38] = {0};
        if (isTherePendingReversal(transactionId) == false)
        {
            cleared = true;
            break;
        }

        if (strcmp(transactionId, lastTransactionId) == 0)
        {
            logWarnEx(currentTrxType, lastPanDigit, "Reversal for %s is still pending after retry", transactionId);
            break;
        }

        safe_strcpy(lastTransactionId, sizeof(lastTransactionId), transactionId);
        logInfoEx(currentTrxType, lastPanDigit, "Pushing pending reversal for transaction : %s", transactionId);
        performReversal(transactionId, true, "E2");
    }

    if (attempt == MAX_REVERSALS_PER_PUSH)
    {
        char transactionId[38] = {0};
        cleared = (isTherePendingReversal(transactionId) == false);
    }

    unlockHost();
    return cleared;
}

/**
 * Initialize the static data for the host communication
 **/
int initializeHostStaticData()
{
    ISO8583_STATIC_DATA sd;
    memcpy(sd.TPDU, appConfig.tpdu, sizeof(appConfig.tpdu));
    memcpy(sd.DE22_POS_ENTRY_MODE, "72", sizeof("72"));
    memcpy(sd.DE24_NII, appConfig.nii, sizeof(appConfig.nii));
    memcpy(sd.DE25_POS_CONDITION_CODE, "02", sizeof("02"));
    memcpy(sd.DE41_TERMINAL_ID, appConfig.terminalId, sizeof(appConfig.terminalId));
    memcpy(sd.DE42_CARD_ACCEPTOR_ID, appConfig.merchantId, sizeof(appConfig.merchantId));
    memcpy(sd.HOST_IP_ADDRESS, appConfig.hostIP, sizeof(appConfig.hostIP));
    sd.HOST_PORT = appConfig.hostPort;
    sd.TRANSACTION_TIMOUT = appConfig.hostTxnTimeout;

    if (initialize_static_data(&sd) != TXN_SUCCESS)
    {
        return TXN_FAILED;
    }
    return TXN_SUCCESS;
}

/**
 * Process the host offline transaction with host
 **/
TransactionTable processHostOfflineTxn(TransactionTable trxData)
{
    logInfoEx(currentTrxType, lastPanDigit, "Processing transaction : %s", trxData.transactionId);

    char batch[7];
    sprintf(batch, "%06d", trxData.batch);

    OFFLINE_SALE_REQUEST offline_sale_req;
    // memcpy(offline_sale_req.DE02_PAN_NUMBER, trxData.PAN, sizeof(trxData.PAN));
    memcpy(offline_sale_req.DE04_TXN_AMOUNT, trxData.amount, sizeof(trxData.amount));
    memcpy(offline_sale_req.DE11_STAN, trxData.stan, sizeof(trxData.stan));
    memcpy(offline_sale_req.DE12_TXN_TIME, trxData.time, sizeof(trxData.time));
    memcpy(offline_sale_req.DE13_TXN_DATE, trxData.date, sizeof(trxData.date));

    memcpy(offline_sale_req.DE02_PAN_NUMBER, trxData.panEncrypted, sizeof(offline_sale_req.DE02_PAN_NUMBER));
    // memcpy(offline_sale_req.DE35_TRACK_2_DATA, trxData.track2Enc, sizeof(trxData.track2Enc));

    char ksn[45];
    safe_strcpy(ksn, sizeof(ksn), "0020");
    safe_strcat(ksn, sizeof(ksn), trxData.ksn);
    memcpy(offline_sale_req.DE53_SECURITY_DATA, ksn, sizeof(ksn));

    memcpy(offline_sale_req.DE56_BATCH_NUMBER, batch, sizeof(batch));

    offline_sale_req.DE55_ICC_DATA.value = (char *)malloc(trxData.iccDataLen + 1);
    memcpy(offline_sale_req.DE55_ICC_DATA.value, trxData.iccData, trxData.iccDataLen);
    offline_sale_req.DE55_ICC_DATA.value[trxData.iccDataLen] = '\0';
    offline_sale_req.DE55_ICC_DATA.len = trxData.iccDataLen;

    memcpy(offline_sale_req.DE62_INVOICE_NUMBER, trxData.stan, sizeof(trxData.stan));
    memset(offline_sale_req.DE37_RRN, 0x00, sizeof(offline_sale_req.DE37_RRN));

    // Generate narration data for Field 63
    // EXT 120 GLB DR 2700           22122317000012345678902312000001
    // char narrData[] = "EXT 120 GLB DR 2700           22122317000012345678902312000001";
    char narration[63];
    generateNarrationData(appConfig.stationId, trxData.acqTransactionId, trxData.acqUniqueTransactionId,
                          trxData.amount, narration, sizeof(narration));
    /*
    safe_strcpy(narration, "EXT ");
    safe_strcat(narration, appConfig.stationId);
    safe_strcat(narration, " GLB DR ");
    char onlyAmount[5];
    memcpy(onlyAmount, &trxData.amount[8], 4);
    safe_strcat(narration, onlyAmount);
    int len = strlen(narration);
    int max = 30 - len;
    for (int i = 0; i < max; i++)
    {
        safe_strcat(narration, " ");
    }
    safe_strcat(narration, trxData.acqTransactionId);
    safe_strcat(narration, trxData.acqUniqueTransactionId);

    logDataEx(currentTrxType, lastPanDigit, "Narration data generated : %s", narration);
    logDataEx(currentTrxType, lastPanDigit, "Narration length : %d", strlen(narration));
    */

    char narrationHex[125];
    string2hexString(narration, narrationHex, sizeof(narrationHex));
    logDataEx(currentTrxType, lastPanDigit, "Narration in hex : %s", narrationHex);

    offline_sale_req.DE63_NARRATION_DATA.len = 124;
    offline_sale_req.DE63_NARRATION_DATA.value = (char *)malloc(124 + 1);
    memcpy(offline_sale_req.DE63_NARRATION_DATA.value, narrationHex, 124);
    offline_sale_req.DE63_NARRATION_DATA.value[124] = '\0';

    OFFLINE_SALE_RESPONSE offline_sale_resp;
    ISO8583_ERROR_CODES ret = TXN_FAILED;

    ret = process_offline_sale_transaction(&offline_sale_req, &offline_sale_resp);

    updateHostRawResponse(trxData.transactionId, HOST_RAW_RESPONSE_TXN, offline_sale_resp.RAW_RESPONSE_HEX);
    free(offline_sale_resp.RAW_RESPONSE_HEX);
    offline_sale_resp.RAW_RESPONSE_HEX = NULL;

    free(offline_sale_req.DE55_ICC_DATA.value);
    free(offline_sale_req.DE63_NARRATION_DATA.value);

    if (ret == TXN_SUCCESS)
    {
        sprintf(trxData.hostErrorCategory, "%s", "");
        logDataEx(currentTrxType, lastPanDigit, "Amount Received : %s", offline_sale_resp.DE04_TXN_AMOUNT);
        logDataEx(currentTrxType, lastPanDigit, "Stan Received: %s", offline_sale_resp.DE11_STAN);
        logDataEx(currentTrxType, lastPanDigit, "Txn Time Received : %s", offline_sale_resp.DE12_TXN_TIME);
        logDataEx(currentTrxType, lastPanDigit, "Txn Date Received : %s", offline_sale_resp.DE13_TXN_DATE);

        if (offline_sale_resp.DE37_RRN != NULL)
        {
            logInfoEx(currentTrxType, lastPanDigit, "RRN Received : %s", offline_sale_resp.DE37_RRN);
            sprintf(trxData.rrn, "%s", offline_sale_resp.DE37_RRN);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        if (offline_sale_resp.DE38_AUTH_CODE != NULL)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Authcode Received : %s", offline_sale_resp.DE38_AUTH_CODE);
            sprintf(trxData.authCode, "%s", offline_sale_resp.DE38_AUTH_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        if (offline_sale_resp.DE39_RESPONSE_CODE != NULL)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Response Code Received : %s", offline_sale_resp.DE39_RESPONSE_CODE);
            sprintf(trxData.hostResultCode, "%s", offline_sale_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            safe_strcpy(trxData.hostResultCode, sizeof(trxData.hostResultCode), "00");
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        if (strcmp(trxData.hostResultCode, "00") == 0)
        {
            sprintf(trxData.hostStatus, "%s", STATUS_SUCCESS);
            sprintf(trxData.hostError, "%s", "");

            doLock();
            activePendingTxnCount--;
            logDataEx(currentTrxType, lastPanDigit, "Offline trxn result is success");
            logDataEx(currentTrxType, lastPanDigit, "Active pending transaction count decreased and now is : %d", activePendingTxnCount);
            if (activePendingTxnCount < appConfig.minRequiredForOnline)
            {
                logWarnEx(currentTrxType, lastPanDigit, "Now the transaction is below minRequiredForOnline, making the device online");
                DEVICE_STATUS = STATUS_ONLINE;
            }
            printDeviceStatus();
            doUnLock();
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Response code received : %s", trxData.hostResultCode);
            logWarnEx(currentTrxType, lastPanDigit, "Response code received is not approved, so left it as in pending");
        }
    }
    else
    {
        sprintf(trxData.hostError, "%s", getHostErrorString(ret));
        logWarnEx(currentTrxType, lastPanDigit, "Host error : %s", getHostErrorString(ret));
        logWarnEx(currentTrxType, lastPanDigit, "Max Retry for failure : %d", appConfig.hostMaxRetry);

        if (ret == TXN_HOST_CONNECTION_TIMEOUT || ret == TXN_RECEIVE_FROM_HOST_TIMEOUT)
        {
            sprintf(trxData.hostErrorCategory, "%s", HOST_ERROR_CATEGORY_TIMEOUT);
        }

        trxData.hostRetry++;
    }

    return trxData;
}

/**
 * Initiate the host pending transactions from a thread
 **/
// void handleHostOfflineTransactions(size_t timer_id, void * user_data)
void *handleHostOfflineTransactions()
{
    if (isOfflineTrxOngoing)
    {
        logDataEx(currentTrxType, lastPanDigit, "Host offline sale transaction thread already triggered");
        return (void *)0;
    }

    isOfflineTrxOngoing = true;
    logDataEx(currentTrxType, lastPanDigit, "Host offline sale transaction thread triggered");
    logDataEx(currentTrxType, lastPanDigit, "Host process interval : %d", appConfig.hostProcessTimeInMinutes);
    int waitTime = appConfig.hostProcessTimeInMinutes * 60;
    // waitTime = 0;
    int counter = 1;
    while (1)
    {
        if (shutdown_requested)
        {
            logErrorEx("L3-App", "HostOfflineTrx", "Shutting down the host pending transaction thread");
            isOfflineTrxOngoing = false;
            return NULL;
        }

        logDataEx(currentTrxType, lastPanDigit, "Initiating the host pending transaction, counter : %d", counter);
        processHostPendingTransactions();
        logDataEx(currentTrxType, lastPanDigit, "Host pending transaction process completed. Now sleeping for %d seconds.", waitTime);
        counter++;
        // Sleep in 1-second intervals so shutdown is detected quickly
        for (int i = 0; i < waitTime; i++)
        {
            if (shutdown_requested)
            {
                logErrorEx("L3-App", "HostOfflineTrx", "Shutting down the host pending transaction");
                isOfflineTrxOngoing = false;
                return NULL;
            }
            sleep(1);
        }
    }
    isOfflineTrxOngoing = false;
}

/**
 * Start the reversal process with sleep time
 */
void *startReversalThread()
{
    logDataEx(currentTrxType, lastPanDigit, "Reversal Thread Triggered");
    logDataEx(currentTrxType, lastPanDigit, "Reversal process interval : %d", appConfig.reversalTimeInMinutes);
    int waitTime = appConfig.reversalTimeInMinutes * 60;
    int counter = 1;
    while (1)
    {
        logDataEx(currentTrxType, lastPanDigit, "Initiating the reversal process, counter : %d", counter);

        // Do not allow cancellation while holding the host lock / talking to the host,
        // otherwise a cancelled thread could leave the host lock held and hang the shutdown.
        int oldCancelState;
        pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &oldCancelState);
        verifyAndDoReversal();
        pthread_setcancelstate(oldCancelState, NULL);

        logDataEx(currentTrxType, lastPanDigit, "Reversal process done. Now sleeping for %d seconds.", waitTime);
        counter++;

        for (int i = 0; i < waitTime; i++)
        {
            if (shutdown_requested)
            {
                logErrorEx("L3-App", "Reversal", "Shutting down the reversal thread");
                return NULL;
            }
            if (reversalRunRequested)
            {
                logInfoEx("L3-App", "Reversal", "Immediate reversal run requested");
                reversalRunRequested = 0;
                break;
            }
            sleep(1);
        }
    }
}

/**
 * To verify whether we need to do reversal and do it
 */
void verifyAndDoReversal()
{
    char transactionId[38] = {0};
    if (isTherePendingReversal(transactionId) == true)
    {
        logInfoEx(currentTrxType, lastPanDigit, "There is a pending reversal, trying to send to host");
        logInfoEx(currentTrxType, lastPanDigit, "Transaction id for reversal : %s", transactionId);
        if (pushPendingReversals() == false)
        {
            logWarnEx(currentTrxType, lastPanDigit, "Pending reversal(s) could not be cleared, will retry later");
        }

        // if (isReversalOngoing == true)
        // {
        //     logDataEx(currentTrxType, lastPanDigit, "There is already ongoing reversal, so thread no need to do again.");
        //     return;
        // }
        // TransactionTable trxTable = getTransactionTableData(transactionId);

        // if (strlen(trxTable.reversalMac) == 0)
        // {
        //     if (appConfig.useAirtelHost)
        //     {
        //         safe_strcpy(trxTable.reversalMac, "NoMac");
        //     }
        //     else
        //     {
        //         logDataEx(currentTrxType, lastPanDigit, "There is no reversal mac present so generating it");
        //         // trxTable = generateMacReversal(trxTable, REVERSAL_CODE_22);
        //         // trxTable = generateMacEcho(trxTable, REVERSAL_CODE_22);
        //     }
        //     safe_strcpy(trxTable.reversalInputResponseCode, REVERSAL_CODE_22);
        //     safe_strcpy(trxTable.reversalStatus, STATUS_PENDING);
        //     updateReversalPreData(trxTable);
        // }
        // performReversal(trxTable);
    }
    else
    {
        logDataEx(currentTrxType, lastPanDigit, "There are no pending reversals");
    }
}

/**
 * Perform the reversal with host
 **/
static void performReversalLocked(const char *transactionId, bool isTimeOut, const char *responseCode);

void performReversal(const char *transactionId, bool isTimeOut, const char *responseCode)
{
    lockHost();

    // Another thread may have already sent (or cleared) this reversal while we were waiting for the lock
    TransactionTable current = getTransactionTableData(transactionId);
    if (strcmp(current.reversalStatus, STATUS_PENDING) != 0)
    {
        logInfoEx(currentTrxType, lastPanDigit, "Reversal for %s is not pending anymore (status : %s), skipping",
                  transactionId, current.reversalStatus);
        unlockHost();
        return;
    }

    performReversalLocked(transactionId, isTimeOut, responseCode);
    unlockHost();
}

static void performReversalLocked(const char *transactionId, bool isTimeOut, const char *responseCode)
{
    logInfoEx(currentTrxType, lastPanDigit, "Going to perform the reversal for transaction : %s", transactionId);
    logInfoEx(currentTrxType, lastPanDigit, "Time out scenario : %d", isTimeOut);

    TransactionTable trxTable = getTransactionTableData(transactionId);
    logDataEx(currentTrxType, lastPanDigit, "STAN : %s", trxTable.stan);
    logInfoEx(currentTrxType, lastPanDigit, "Reversal retry count : %d, Max allowed : %d",
              trxTable.reversalRetryCount, appConfig.reversalRetryCount);

    if (appConfig.reversalRetryCount > 0 && trxTable.reversalRetryCount >= appConfig.reversalRetryCount)
    {
        logWarnEx(currentTrxType, lastPanDigit, "Reversal retry limit reached, auto clearing the reversal for : %s", transactionId);
        clearReversalAuto(transactionId);
        return;
    }

    REVERSAL_REQUEST reversal_request;

    memcpy(reversal_request.DE03_PROC_CODE, trxTable.processingCode, sizeof(reversal_request.DE03_PROC_CODE));
    memcpy(reversal_request.DE04_TXN_AMOUNT, trxTable.amount, sizeof(reversal_request.DE04_TXN_AMOUNT));
    memcpy(reversal_request.DE11_STAN, trxTable.stan, sizeof(reversal_request.DE11_STAN));
    memcpy(reversal_request.DE12_TXN_TIME, trxTable.time, sizeof(reversal_request.DE12_TXN_TIME));
    memcpy(reversal_request.DE13_TXN_DATE, trxTable.date, sizeof(reversal_request.DE13_TXN_DATE));

    // memcpy(reversal_request.DE35_TRACK_2_DATA, trxTable.track2, trxTable.track2Len);
    // reversal_request.DE35_TRACK_2_DATA[trxTable.track2Len - 1] = '\0';
    if (isTimeOut == false)
    {
        // responseCode : E1 in general
        memcpy(reversal_request.DE37_RRN, trxTable.rrn, sizeof(reversal_request.DE37_RRN));
        memcpy(reversal_request.DE38_AUTH_CODE, trxTable.authCode, sizeof(reversal_request.DE38_AUTH_CODE));
        // memcpy(reversal_request.DE39_RESPONSE_CODE, trxTable.responseCode, sizeof(reversal_request.DE39_RESPONSE_CODE));
        memcpy(reversal_request.DE39_RESPONSE_CODE, responseCode, sizeof(reversal_request.DE39_RESPONSE_CODE));
    }
    else
    {
        // responseCode : E2 in general
        memcpy(reversal_request.DE39_RESPONSE_CODE, responseCode, sizeof(reversal_request.DE39_RESPONSE_CODE));
        logInfoEx(currentTrxType, lastPanDigit, "Time out scenario so no RRN / Auth is sent to host only response code E2");
    }

    reversal_request.DE55_ICC_DATA.value = (char *)malloc(trxTable.iccDataLen + 1);
    memcpy(reversal_request.DE55_ICC_DATA.value, trxTable.iccData, trxTable.iccDataLen);
    reversal_request.DE55_ICC_DATA.value[trxTable.iccDataLen] = '\0';
    reversal_request.DE55_ICC_DATA.len = trxTable.iccDataLen;

    memcpy(reversal_request.DE62_INVOICE_NUMBER, trxTable.stan, sizeof(reversal_request.DE62_INVOICE_NUMBER));

    reversal_request.DE63_PRIVATE_DATA.value = (char *)malloc(3);
    safe_strcpy(reversal_request.DE63_PRIVATE_DATA.value, 3, "03");
    reversal_request.DE63_PRIVATE_DATA.value[2] = '\0';
    reversal_request.DE63_PRIVATE_DATA.len = 2;

    REVERSAL_RESPONSE reversal_response;
    int txn = REVERSAL;
    if (isTimeOut == true)
        txn = REVERSAL_TIMEOUT;

    ISO8583_ERROR_CODES ret = process_reversal_transaction(&reversal_request, &reversal_response, txn);

    updateHostRawResponse(transactionId, HOST_RAW_RESPONSE_REVERSAL, reversal_response.RAW_RESPONSE_HEX);
    free(reversal_response.RAW_RESPONSE_HEX);
    reversal_response.RAW_RESPONSE_HEX = NULL;

    logDataEx(currentTrxType, lastPanDigit, "Reversal Return code : %d", ret);

    free(reversal_request.DE55_ICC_DATA.value);
    free(reversal_request.DE63_PRIVATE_DATA.value);

    if (ret == TXN_SUCCESS)
    {
        logDataEx(currentTrxType, lastPanDigit, "Amount Received: %s", reversal_response.DE04_TXN_AMOUNT);
        logDataEx(currentTrxType, lastPanDigit, "Stan Received : %s", reversal_response.DE11_STAN);
        logDataEx(currentTrxType, lastPanDigit, "Txn Time Received : %s", reversal_response.DE12_TXN_TIME);
        logDataEx(currentTrxType, lastPanDigit, "Txn Date Received : %s", reversal_response.DE13_TXN_DATE);
        logDataEx(currentTrxType, lastPanDigit, "RRN Received : %s", reversal_response.DE37_RRN);
        logDataEx(currentTrxType, lastPanDigit, "Auth Code Received : %s", reversal_response.DE38_AUTH_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Response Code Received : %s", reversal_response.DE39_RESPONSE_CODE);

        if (strcmp(reversal_response.DE39_RESPONSE_CODE, "00") == 0)
        {
            char txnStatus[50];
            safe_strcpy(txnStatus, sizeof(txnStatus), trxTable.txnStatus);
            logDataEx(currentTrxType, lastPanDigit, "Current transaction status : %s", txnStatus);
            if (strcmp(trxTable.txnStatus, STATUS_PENDING) == 0)
            {
                safe_strcpy(txnStatus, sizeof(txnStatus), STATUS_FAILURE);
            }
            logDataEx(currentTrxType, lastPanDigit, "Updated transaction status : %s", txnStatus);

            updateReversalStatus(transactionId, STATUS_SUCCESS, txnStatus,
                                 reversal_response.DE37_RRN, reversal_response.DE38_AUTH_CODE,
                                 reversal_response.DE39_RESPONSE_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Reversal declined by host with response code : %s", reversal_response.DE39_RESPONSE_CODE);
            incrementReversalRetryCount(transactionId);
        }
    }
    else
    {
        logDataEx(currentTrxType, lastPanDigit, "Reversal Error  : %d", ret);
        incrementReversalRetryCount(transactionId);
    }
}

/**
 * Get the  host error as string
 **/
const char *getHostErrorString(ISO8583_ERROR_CODES errorCode)
{
    switch (errorCode)
    {
    case TXN_HOST_CONNECTION_FAILED:
        return "Host connection failed";
        break;

    case TXN_SEND_TO_HOST_FAILED:
        return "Sending data to host failed";
        break;

    case TXN_RECEIVE_FROM_HOST_FAILED:
        return "Received from host failed";
        break;

    case TXN_HOST_CONNECTION_TIMEOUT:
        return "Host connection timeout";
        break;

    case TXN_RECEIVE_FROM_HOST_TIMEOUT:
        return "Receive from host timeout";
        break;

    case TXN_PACK_VALIDATION_FAILED:
    case TXN_PACK_FAILED:
        return "Data pack validation failed";
        break;

    case TXN_PARSE_VALIDATION_FAILED:
    case TXN_PARSE_FAILED:
        return "Parse validation failed";
        break;

    case TXN_REVERSAL_PENDING:
        return "Previous reversal pending, not sent to host";
        break;

    default:
        return "Error in processing with the host.";
        break;
    }
}

/**
 * Perform the balance update with host
 **/
void performHostBalanceUpdate(struct transactionData trxData, long batchCounter,
                              uint8_t *response, size_t *response_len)
{
    char stan[7];
    sprintf(stan, "%06ld", trxData.txnCounter);
    logDataEx(currentTrxType, lastPanDigit, "STAN : %s", stan);

    char batch[7];
    sprintf(batch, "%06ld", batchCounter);
    logDataEx(currentTrxType, lastPanDigit, "Batch : %s", batch);

    BALANCE_UPDATE_REQUEST bal_update_req;
    memcpy(bal_update_req.DE11_STAN, stan, sizeof(stan));

    // Amount is always 0 for balance update
    memcpy(bal_update_req.DE04_TXN_AMOUNT, "0", sizeof("0"));

    memcpy(bal_update_req.DE35_TRACK_2_DATA, trxData.track2Enc, sizeof(trxData.track2Enc));

    char ksn[45];
    safe_strcpy(ksn, sizeof(ksn), "0020");
    safe_strcat(ksn, sizeof(ksn), trxData.ksn);
    memcpy(bal_update_req.DE53_SECURITY_DATA, ksn, sizeof(ksn));

    bal_update_req.DE55_ICC_DATA.value = (char *)malloc(trxData.iccDataLen + 1);
    memcpy(bal_update_req.DE55_ICC_DATA.value, trxData.iccData, trxData.iccDataLen);
    bal_update_req.DE55_ICC_DATA.value[trxData.iccDataLen] = '\0';
    bal_update_req.DE55_ICC_DATA.len = trxData.iccDataLen;

    memcpy(bal_update_req.DE56_BATCH_NUMBER, batch, sizeof(batch));
    memcpy(bal_update_req.DE62_INVOICE_NUMBER, stan, sizeof(stan));

    lockHost();

    // Never send a new balance update while an earlier one may still be live on the host
    bool canSendToHost = pushPendingReversals();

    createTxnDataForOnline(trxData);

    BALANCE_UPDATE_RESPONSE bal_update_resp;
    memset(&bal_update_resp, 0, sizeof(bal_update_resp));
    ISO8583_ERROR_CODES ret = TXN_REVERSAL_PENDING;
    bool requestSent = false;

    if (canSendToHost)
    {
        // Mark the reversal pending BEFORE sending, it is cleared only when a valid response is received.
        // This covers timeouts, unparsable responses and the app/device going down mid transaction.
        updateReversalStatusOnly(trxData.transactionId, STATUS_PENDING);

        iso8583_clear_request_sent();
        ret = process_balance_update_transaction(&bal_update_req, &bal_update_resp);
        requestSent = iso8583_was_request_sent();
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Earlier reversal still pending, balance update not sent to host");
    }

    free(bal_update_req.DE55_ICC_DATA.value);

    if (ret == TXN_SUCCESS)
    {
        logDataEx(currentTrxType, lastPanDigit, "Stan Received: %s", bal_update_resp.DE11_STAN);
        logDataEx(currentTrxType, lastPanDigit, "Txn Time Received : %s", bal_update_resp.DE12_TXN_TIME);
        logDataEx(currentTrxType, lastPanDigit, "Txn Date Received : %s", bal_update_resp.DE13_TXN_DATE);
        logDataEx(currentTrxType, lastPanDigit, "RRN Received : %s", bal_update_resp.DE37_RRN);
        logDataEx(currentTrxType, lastPanDigit, "Authcode Received : %s", bal_update_resp.DE38_AUTH_CODE);
        logDataEx(currentTrxType, lastPanDigit, "bal_update_response Code Received : %s", bal_update_resp.DE39_RESPONSE_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Field 55 Received : %s", bal_update_resp.DE55_ICC_DATA.value);

        *response_len = 4;
        response[0] = 0x8A;
        response[1] = 0x02;
        response[2] = (uint8_t)bal_update_resp.DE39_RESPONSE_CODE[0];
        response[3] = (uint8_t)bal_update_resp.DE39_RESPONSE_CODE[1];

        if (bal_update_resp.DE55_ICC_DATA.value != NULL)
        {
            *response_len = 4 + bal_update_resp.DE55_ICC_DATA.len / 2;
            uint8_t issuer_authentication_data[96] = {0};
            size_t issuer_authentication_data_len = bal_update_resp.DE55_ICC_DATA.len / 2;

            libtlv_hex_to_bin(bal_update_resp.DE55_ICC_DATA.value, issuer_authentication_data,
                              &issuer_authentication_data_len);

            logDataEx(currentTrxType, lastPanDigit, "91 Length : %d", issuer_authentication_data_len);
            for (int i = 0; i < issuer_authentication_data_len; i++)
            {
                response[i + 4] = issuer_authentication_data[i];
            }
        }
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Host data failed with error code : %d", ret);
    }

    updateHostRawResponse(trxData.transactionId, HOST_RAW_RESPONSE_TXN, bal_update_resp.RAW_RESPONSE_HEX);
    free(bal_update_resp.RAW_RESPONSE_HEX);
    bal_update_resp.RAW_RESPONSE_HEX = NULL;

    doBalanceUpdateHostResponseInDb(bal_update_resp, trxData.transactionId, ret, requestSent);

    unlockHost();
}

/**
 * Update the balance update txn host response in db
 **/
void doBalanceUpdateHostResponseInDb(BALANCE_UPDATE_RESPONSE bal_update_resp,
                                     const char *transactionId, int hostResult, bool requestSent)
{
    TransactionTable trxTable = getTransactionTableData(transactionId);
    logDataEx(currentTrxType, lastPanDigit, "Transaction id received : %s", trxTable.transactionId);
    sprintf(trxTable.reversalStatus, "%s", "");
    bool isReversal = false;

    if (hostResult == 0)
    {
        if (bal_update_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", bal_update_resp.DE37_RRN);
        }
        else
        {
            memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        if (bal_update_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", bal_update_resp.DE38_AUTH_CODE);
        }
        else
        {
            memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        if (bal_update_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", bal_update_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        if (bal_update_resp.DE55_ICC_DATA.value != NULL)
        {
            // Get the update amount from the last 6 byte data
            // TODO : Parse using TLV
            char updateAmount[13];
            int j = 0;
            int iccLen = bal_update_resp.DE55_ICC_DATA.len;
            for (int i = iccLen - 12; i < iccLen; i++)
            {
                updateAmount[j++] = bal_update_resp.DE55_ICC_DATA.value[i];
            }
            updateAmount[j] = '\0';
            logDataEx(currentTrxType, lastPanDigit, "Updated amount received : %s", updateAmount);
            sprintf(trxTable.updateAmount, "%s", updateAmount);
        }
        else
        {
            memset(trxTable.updateAmount, 0, sizeof(trxTable.updateAmount));
        }

        if (strcmp(trxTable.hostResultCode, "00") == 0)
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_SUCCESS);
        }
        else
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        }
    }
    else
    {
        sprintf(trxTable.hostError, "%s", getHostErrorString(hostResult));
        logWarnEx(currentTrxType, lastPanDigit, "Host error : %s", getHostErrorString(hostResult));
        sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        logErrorEx(currentTrxType, lastPanDigit, "Host Failed");
        trxTable.hostRetry++;

        memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
        if (bal_update_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", bal_update_resp.DE37_RRN);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
        if (bal_update_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", bal_update_resp.DE38_AUTH_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
        if (bal_update_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", bal_update_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        memset(trxTable.reversalStatus, 0, sizeof(trxTable.reversalStatus));
        if (requestSent)
        {
            // Request reached the host but no valid response was obtained (timeout, connection
            // dropped, unparsable response...). The host may have processed it, so reverse it.
            logInfoEx(currentTrxType, lastPanDigit, "Request was sent but no valid response, reversal required");
            sprintf(trxTable.reversalStatus, STATUS_PENDING);
            isReversal = true;
        }
        else
        {
            logInfoEx(currentTrxType, lastPanDigit, "Request never reached the host, No Reversal required");
        }
    }

    updateHostResponse(trxTable);

    if (isReversal)
    {
        performReversal(transactionId, true, "E2");
    }
}

/**
 * Perform the service create with host
 **/
void performHostServiceCreate(struct transactionData trxData, long batchCounter,
                              uint8_t *response, size_t *response_len)
{
    char stan[7];
    sprintf(stan, "%06ld", trxData.txnCounter);
    logDataEx(currentTrxType, lastPanDigit, "STAN : %s", stan);

    char batch[7];
    sprintf(batch, "%06ld", batchCounter);
    logDataEx(currentTrxType, lastPanDigit, "Batch : %s", batch);

    SERVICE_CREATE_REQUEST service_create_req;
    memcpy(service_create_req.DE11_STAN, stan, sizeof(stan));

    // Amount is always 0 for service create
    memcpy(service_create_req.DE04_TXN_AMOUNT, "0", sizeof("0"));

    memcpy(service_create_req.DE35_TRACK_2_DATA, trxData.track2Enc, sizeof(trxData.track2Enc));
    logDataEx(currentTrxType, lastPanDigit, "Track 2 : %s", service_create_req.DE35_TRACK_2_DATA);

    char ksn[45];
    safe_strcpy(ksn, sizeof(ksn), "0020");
    safe_strcat(ksn, sizeof(ksn), trxData.ksn);
    memcpy(service_create_req.DE53_SECURITY_DATA, ksn, sizeof(ksn));
    logDataEx(currentTrxType, lastPanDigit, "KSN : %s", service_create_req.DE53_SECURITY_DATA);

    service_create_req.DE55_ICC_DATA.value = (char *)malloc(trxData.iccDataLen + 1);
    memcpy(service_create_req.DE55_ICC_DATA.value, trxData.iccData, trxData.iccDataLen);
    service_create_req.DE55_ICC_DATA.value[trxData.iccDataLen] = '\0';
    service_create_req.DE55_ICC_DATA.len = trxData.iccDataLen;

    memcpy(service_create_req.DE56_BATCH_NUMBER, batch, sizeof(batch));
    memcpy(service_create_req.DE62_INVOICE_NUMBER, stan, sizeof(stan));

    // Serialize with reversals / other online transactions (no reversal is needed for service create)
    lockHost();

    createTxnDataForOnline(trxData);

    SERVICE_CREATE_RESPONSE service_create_resp;
    ISO8583_ERROR_CODES ret = process_service_create_transaction(&service_create_req, &service_create_resp);

    free(service_create_req.DE55_ICC_DATA.value);

    if (ret == TXN_SUCCESS)
    {
        logDataEx(currentTrxType, lastPanDigit, "Stan Received: %s", service_create_resp.DE11_STAN);
        logDataEx(currentTrxType, lastPanDigit, "Txn Time Received : %s", service_create_resp.DE12_TXN_TIME);
        logDataEx(currentTrxType, lastPanDigit, "Txn Date Received : %s", service_create_resp.DE13_TXN_DATE);
        logDataEx(currentTrxType, lastPanDigit, "RRN Received : %s", service_create_resp.DE37_RRN);
        logDataEx(currentTrxType, lastPanDigit, "Authcode Received : %s", service_create_resp.DE38_AUTH_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Response Code Received : %s", service_create_resp.DE39_RESPONSE_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Field 55 Received : %s", service_create_resp.DE55_ICC_DATA.value);

        *response_len = 4;
        response[0] = 0x8A;
        response[1] = 0x02;
        response[2] = (uint8_t)service_create_resp.DE39_RESPONSE_CODE[0];
        response[3] = (uint8_t)service_create_resp.DE39_RESPONSE_CODE[1];

        if (service_create_resp.DE55_ICC_DATA.value != NULL)
        {
            *response_len = 4 + service_create_resp.DE55_ICC_DATA.len / 2;
            uint8_t issuer_authentication_data[96] = {0};
            size_t issuer_authentication_data_len = service_create_resp.DE55_ICC_DATA.len / 2;

            libtlv_hex_to_bin(service_create_resp.DE55_ICC_DATA.value, issuer_authentication_data,
                              &issuer_authentication_data_len);

            logDataEx(currentTrxType, lastPanDigit, "91 Length : %d", issuer_authentication_data_len);
            for (int i = 0; i < issuer_authentication_data_len; i++)
            {
                response[i + 4] = issuer_authentication_data[i];
            }
        }
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Service Create Host data failed with error code : %d", ret);
    }

    updateHostRawResponse(trxData.transactionId, HOST_RAW_RESPONSE_TXN, service_create_resp.RAW_RESPONSE_HEX);
    free(service_create_resp.RAW_RESPONSE_HEX);
    service_create_resp.RAW_RESPONSE_HEX = NULL;

    doServiceCreateUpdateHostResponseInDb(service_create_resp, trxData.transactionId, ret);

    unlockHost();
}

/**
 * Update the service create txn host response in db
 **/
void doServiceCreateUpdateHostResponseInDb(SERVICE_CREATE_RESPONSE service_create_resp,
                                           const char *transactionId, int hostResult)
{
    TransactionTable trxTable = getTransactionTableData(transactionId);
    logDataEx(currentTrxType, lastPanDigit, "Transaction id received : %s", trxTable.transactionId);
    sprintf(trxTable.reversalStatus, "%s", "");
    bool isReversal = false;

    if (hostResult == 0)
    {
        if (service_create_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", service_create_resp.DE37_RRN);
        }
        else
        {
            memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        if (service_create_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", service_create_resp.DE38_AUTH_CODE);
        }
        else
        {
            memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        if (service_create_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", service_create_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        memset(trxTable.updateAmount, 0, sizeof(trxTable.updateAmount));

        if (strcmp(trxTable.hostResultCode, "00") == 0)
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_SUCCESS);
        }
        else
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        }
    }
    else
    {
        sprintf(trxTable.hostError, "%s", getHostErrorString(hostResult));
        logWarnEx(currentTrxType, lastPanDigit, "Host error : %s", getHostErrorString(hostResult));
        sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        logErrorEx(currentTrxType, lastPanDigit, "Host Failed");
        trxTable.hostRetry++;

        memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
        if (service_create_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", service_create_resp.DE37_RRN);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
        if (service_create_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", service_create_resp.DE38_AUTH_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
        if (service_create_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", service_create_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        memset(trxTable.reversalStatus, 0, sizeof(trxTable.reversalStatus));
        if (hostResult == TXN_RECEIVE_FROM_HOST_FAILED ||
            hostResult == TXN_RECEIVE_FROM_HOST_TIMEOUT)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Service create no need for reversal");
            // sprintf(trxTable.reversalStatus, STATUS_PENDING);
            // isReversal = true;
        }
        else
        {
            logInfoEx(currentTrxType, lastPanDigit, "Host failed with error, No Reversal required");
        }
    }

    updateHostResponse(trxTable);

    if (isReversal)
    {
        // performReversal(transactionId, true, "E2");
    }
}

/**
 * Perform the money add with host
 **/
void performHostMoneyAdd(struct transactionData trxData, long batchCounter,
                         uint8_t *response, size_t *response_len)
{
    char stan[7];
    sprintf(stan, "%06ld", trxData.txnCounter);
    logDataEx(currentTrxType, lastPanDigit, "STAN : %s", stan);

    char batch[7];
    sprintf(batch, "%06ld", batchCounter);
    logDataEx(currentTrxType, lastPanDigit, "Batch : %s", batch);

    MONEY_ADD_REQUEST money_add_req;
    memcpy(money_add_req.DE11_STAN, stan, sizeof(stan));

    char sAmount[13];
    convertAmount(trxData.amount, sAmount);

    logDataEx(currentTrxType, lastPanDigit, "Amount for money add : %s", sAmount);
    memcpy(money_add_req.DE04_TXN_AMOUNT, sAmount, sizeof(sAmount));

    memcpy(money_add_req.DE35_TRACK_2_DATA, trxData.track2Enc, sizeof(trxData.track2Enc));

    char ksn[45];
    safe_strcpy(ksn, sizeof(ksn), "0020");
    safe_strcat(ksn, sizeof(ksn), trxData.ksn);
    memcpy(money_add_req.DE53_SECURITY_DATA, ksn, sizeof(ksn));

    money_add_req.DE55_ICC_DATA.value = (char *)malloc(trxData.iccDataLen + 1);
    memcpy(money_add_req.DE55_ICC_DATA.value, trxData.iccData, trxData.iccDataLen);
    money_add_req.DE55_ICC_DATA.value[trxData.iccDataLen] = '\0';
    money_add_req.DE55_ICC_DATA.len = trxData.iccDataLen;

    memcpy(money_add_req.DE56_BATCH_NUMBER, batch, sizeof(batch));
    memcpy(money_add_req.DE62_INVOICE_NUMBER, stan, sizeof(stan));

    char de63StrData[63];
    safe_strcpy(de63StrData, sizeof(de63StrData), trxData.moneyAddTrxType);        // Fund source type
    safe_strcat(de63StrData, sizeof(de63StrData), trxData.acqUniqueTransactionId); // Unique transaction id
    safe_strcat(de63StrData, sizeof(de63StrData), trxData.acqUniqueTransactionId); // Source id

    if (strcmp(trxData.moneyAddTrxType, "04") == 0)
    {
        safe_strcat(de63StrData, sizeof(de63StrData), trxData.moneyAddTid); // Empty TID
        safe_strcat(de63StrData, sizeof(de63StrData), trxData.moneyAddRRN); // Empty RRN
    }
    else
    {
        if (strlen(trxData.moneyAddTid) != 0)
        {
            safe_strcat(de63StrData, sizeof(de63StrData), trxData.moneyAddTid);
        }
        else
        {
            safe_strcat(de63StrData, sizeof(de63StrData), "00000000"); // Empty TID
        }

        if (strlen(trxData.moneyAddRRN) != 0)
        {
            safe_strcat(de63StrData, sizeof(de63StrData), trxData.moneyAddRRN);
        }
        else
        {
            safe_strcat(de63StrData, sizeof(de63StrData), "000000000000"); // Empty RRN
        }
    }

    logDataEx(currentTrxType, lastPanDigit, "Money add data for DE63 : %s", de63StrData);

    char de63Data[125];
    string2hexString(de63StrData, de63Data, sizeof(de63Data));
    logDataEx(currentTrxType, lastPanDigit, "Narration in hex : %s", de63Data);

    money_add_req.DE63_FUND_TYPE.len = 124;
    money_add_req.DE63_FUND_TYPE.value = (char *)malloc(124 + 1);
    memcpy(money_add_req.DE63_FUND_TYPE.value, de63Data, 124);
    money_add_req.DE63_FUND_TYPE.value[124] = '\0';

    lockHost();

    // Never send a new money add while an earlier one may still be live on the host
    bool canSendToHost = pushPendingReversals();

    createTxnDataForOnline(trxData);

    MONEY_ADD_RESPONSE money_add_resp;
    memset(&money_add_resp, 0, sizeof(money_add_resp));
    ISO8583_ERROR_CODES ret = TXN_REVERSAL_PENDING;
    bool requestSent = false;

    if (canSendToHost)
    {
        // Mark the reversal pending BEFORE sending, it is cleared only when a valid response is received
        updateReversalStatusOnly(trxData.transactionId, STATUS_PENDING);

        iso8583_clear_request_sent();
        ret = process_money_add_transaction(&money_add_req, &money_add_resp);
        requestSent = iso8583_was_request_sent();
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Earlier reversal still pending, money add not sent to host");
    }

    free(money_add_req.DE55_ICC_DATA.value);
    free(money_add_req.DE63_FUND_TYPE.value);

    if (ret == TXN_SUCCESS)
    {
        logDataEx(currentTrxType, lastPanDigit, "Stan Received: %s", money_add_resp.DE11_STAN);
        logDataEx(currentTrxType, lastPanDigit, "Txn Time Received : %s", money_add_resp.DE12_TXN_TIME);
        logDataEx(currentTrxType, lastPanDigit, "Txn Date Received : %s", money_add_resp.DE13_TXN_DATE);
        logDataEx(currentTrxType, lastPanDigit, "RRN Received : %s", money_add_resp.DE37_RRN);
        logDataEx(currentTrxType, lastPanDigit, "Authcode Received : %s", money_add_resp.DE38_AUTH_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Money add Code Received : %s", money_add_resp.DE39_RESPONSE_CODE);
        logDataEx(currentTrxType, lastPanDigit, "Field 55 Received : %s", money_add_resp.DE55_ICC_DATA.value);

        *response_len = 4;
        response[0] = 0x8A;
        response[1] = 0x02;
        response[2] = (uint8_t)money_add_resp.DE39_RESPONSE_CODE[0];
        response[3] = (uint8_t)money_add_resp.DE39_RESPONSE_CODE[1];

        if (money_add_resp.DE55_ICC_DATA.value != NULL)
        {
            *response_len = 4 + money_add_resp.DE55_ICC_DATA.len / 2;
            uint8_t issuer_authentication_data[96] = {0};
            size_t issuer_authentication_data_len = money_add_resp.DE55_ICC_DATA.len / 2;

            libtlv_hex_to_bin(money_add_resp.DE55_ICC_DATA.value, issuer_authentication_data,
                              &issuer_authentication_data_len);

            logDataEx(currentTrxType, lastPanDigit, "91 Length : %d", issuer_authentication_data_len);
            for (int i = 0; i < issuer_authentication_data_len; i++)
            {
                response[i + 4] = issuer_authentication_data[i];
            }
        }
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Host data failed with error code : %d", ret);
    }

    updateHostRawResponse(trxData.transactionId, HOST_RAW_RESPONSE_TXN, money_add_resp.RAW_RESPONSE_HEX);
    free(money_add_resp.RAW_RESPONSE_HEX);
    money_add_resp.RAW_RESPONSE_HEX = NULL;

    doMoneyAddHostResponseInDb(money_add_resp, trxData.transactionId, ret, requestSent);

    unlockHost();
}

/**
 * Update the money add txn host response in db
 **/
void doMoneyAddHostResponseInDb(MONEY_ADD_RESPONSE money_add_resp,
                                const char *transactionId, int hostResult, bool requestSent)
{
    TransactionTable trxTable = getTransactionTableData(transactionId);
    logDataEx(currentTrxType, lastPanDigit, "Transaction id received : %s", trxTable.transactionId);
    sprintf(trxTable.reversalStatus, "%s", "");
    bool isReversal = false;

    if (hostResult == 0)
    {
        if (money_add_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", money_add_resp.DE37_RRN);
        }
        else
        {
            memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        if (money_add_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", money_add_resp.DE38_AUTH_CODE);
        }
        else
        {
            memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        if (money_add_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", money_add_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        if (money_add_resp.DE55_ICC_DATA.value != NULL)
        {
            // Get the update amount from the last 6 byte data
            // TODO : Parse using TLV
            char updateAmount[13];
            int j = 0;
            int iccLen = money_add_resp.DE55_ICC_DATA.len;
            for (int i = iccLen - 12; i < iccLen; i++)
            {
                updateAmount[j++] = money_add_resp.DE55_ICC_DATA.value[i];
            }
            updateAmount[j] = '\0';
            logDataEx(currentTrxType, lastPanDigit, "Updated amount received : %s", updateAmount);
            sprintf(trxTable.updateAmount, "%s", updateAmount);
        }
        else
        {
            memset(trxTable.updateAmount, 0, sizeof(trxTable.updateAmount));
        }

        if (strcmp(trxTable.hostResultCode, "00") == 0)
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_SUCCESS);
        }
        else
        {
            sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        }
    }
    else
    {
        sprintf(trxTable.hostError, "%s", getHostErrorString(hostResult));
        logWarnEx(currentTrxType, lastPanDigit, "Host error : %s", getHostErrorString(hostResult));
        sprintf(trxTable.hostStatus, "%s", STATUS_FAILURE);
        logErrorEx(currentTrxType, lastPanDigit, "Host Failed");
        trxTable.hostRetry++;

        memset(trxTable.rrn, 0, sizeof(trxTable.rrn));
        if (money_add_resp.DE37_RRN != NULL)
        {
            sprintf(trxTable.rrn, "%s", money_add_resp.DE37_RRN);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "RRN Not Received");
        }

        memset(trxTable.authCode, 0, sizeof(trxTable.authCode));
        if (money_add_resp.DE38_AUTH_CODE != NULL)
        {
            sprintf(trxTable.authCode, "%s", money_add_resp.DE38_AUTH_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Authcode Not Received %s.", "");
        }

        memset(trxTable.hostResultCode, 0, sizeof(trxTable.hostResultCode));
        if (money_add_resp.DE39_RESPONSE_CODE != NULL)
        {
            sprintf(trxTable.hostResultCode, "%s", money_add_resp.DE39_RESPONSE_CODE);
        }
        else
        {
            logWarnEx(currentTrxType, lastPanDigit, "Response Code Not Received %s.", "");
        }

        memset(trxTable.reversalStatus, 0, sizeof(trxTable.reversalStatus));
        if (requestSent)
        {
            // Request reached the host but no valid response was obtained (timeout, connection
            // dropped, unparsable response...). The host may have processed it, so reverse it.
            logInfoEx(currentTrxType, lastPanDigit, "Request was sent but no valid response, reversal required");
            sprintf(trxTable.reversalStatus, STATUS_PENDING);
            isReversal = true;
        }
        else
        {
            logInfoEx(currentTrxType, lastPanDigit, "Request never reached the host, No Reversal required");
        }
    }

    updateHostResponse(trxTable);

    if (isReversal)
    {
        performReversal(transactionId, true, "E2");
    }
}
