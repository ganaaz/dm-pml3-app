#include <sys/fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>
#include <assert.h>
#include <uuid/uuid.h>

#include <feig/fetpf.h>
#include <libpay/tlv.h>
#include <feig/feig_tags.h>
#include <feig/feig_e2ee_tags.h>
#include <feig/feig_trace_tags.h>
#include <feig/emvco_ep.h>
#include <feig/emvco_tags.h>
#include <feig/sdk.h>
#include <feig/fetrm.h>

#include "include/logutil.h"
#include "include/commonutil.h"
#include "include/pkcshelper.h"
#include "include/hostmanager.h"
#include "include/config.h"
#include "include/feiginit.h"
#include "include/feigtransaction.h"
#include "include/tlvhelper.h"
#include "include/outcomeutil.h"
#include "include/dataexchange.h"
#include "include/rupayservice.h"
#include "include/responsemanager.h"
#include "include/commandmanager.h"
#include "include/dboperations.h"
#include "include/appcodes.h"
#include "include/dukpt-util.h"
#include "ISO/ISO8583_interface.h"
#include "ISO/log.h"
#include "ISO/utils.h"

#define EMVCO_MAX_OUTCOME_LENGTH 4096
#define EMVCO_MAX_UI_REQUEST_LENGTH 1024
#define EMVCO_MAX_ONLINE_RESPONSE_LENGTH 1024
#define EMV_TRACK2 "\x57"
#define EMV_TERMINAL_FLOOR_LIMT "\x9F\x1B"
#define FETPF_PROCEED_DONE_WITHOUT_CARD_REMOVAL "\xDF\xFE\xF1\x00\x01\x02\xDF\xFE\xF1\x02\x03\x00\x00\x00"
#define FETPF_PROCEED_TRY_NEXT_WITH_CARD_FOUND_CB_AT_EVERY_RETRY_LOCAL "\xDF\xFE\xF1\x00\x01\x04"

extern struct applicationData appData;
extern struct applicationConfig appConfig;
extern struct pkcs11 *crypto;
extern struct fetpf *fetpf;
extern pthread_attr_t threadAttr;
extern _Atomic enum device_status DEVICE_STATUS;
extern pthread_mutex_t lockFeigTrx;
extern bool isSecondTap;
extern volatile __sig_atomic_t shutdown_requested;

struct transactionData currentTxnData;
bool canRunTransaction = false;
bool isWaitingForFirstEvent = false;
long long startTrxTime;
long long deEvent;
long long deEndEvent;
long long deAzCompletedTime;
long long trxEndTime;

char currentTrxType[100];
char lastPanDigit[10];

/**
 * Initiate a transaction
 **/
void *processTransaction(void *arg)
{
    logInfoEx(currentTrxType, lastPanDigit, "Starting Thread processTransaction");

    int retVal = 0;
    int rc = 0;
    uint64_t amount_authorized_bin = 0;
    const struct fetpf_ep_transaction_callbacks fetpfCallBacks = {
        .size = sizeof(struct fetpf_ep_transaction_callbacks),
        .surrender = callBackSurrender,
        .card_found = NULL,
        .application_selection = NULL,
        .track2 = callBacktrack2,
        .online_request = callBackOnlineRequest,
        .data_exchange = callBackDataExchange,
        .final_outcome = callBackFinalOutcome,
        .pin_entry = NULL,
        .card_removed = NULL,
        .type_approval_event = NULL,
    };
    int index = 1;

    while (1)
    {
        // --- Shutdown check at top of loop ---
        if (shutdown_requested)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Shutdown requested, exiting processTransaction thread");
            break;
        }

        bool canRun = false;
        enum device_status devStatus;
        pthread_mutex_lock(&lockFeigTrx);
        canRun = canRunTransaction;
        devStatus = DEVICE_STATUS;
        // Safety net: no transaction is running, so a lingering
        // "Stopping Search" status must be cleared, otherwise all
        // further commands are rejected with "stopping, wait".
        if (canRun == false && appData.status == APP_STATUS_STOPPING_SEARCH)
        {
            logInfo("Search thread idle while in stopping state, resetting to Ready");
            changeAppState(APP_STATUS_READY);
        }
        pthread_mutex_unlock(&lockFeigTrx);

        // If there is no request to run then dont run anything
        if (canRun == false)
        {
            usleep(50 * 1000); // 50ms — avoid busy spin
            continue;
        }

        if (devStatus == STATUS_OFFLINE)
        {
            usleep(50 * 1000); // 50ms — avoid busy spin
            continue;
        }

        // For online transactions that can leave a reversal behind, make sure no earlier reversal is
        // pending before waiting for the next card. This matters in loop mode, where the search card
        // check is done only once for the whole loop. Done here (before the tap) to keep the card time short.
        if (strcmp(appData.trxType, TRXTYPE_BALANCE_UPDATE) == 0 ||
            strcmp(appData.trxType, TRXTYPE_MONEY_ADD) == 0 ||
            strcmp(appData.trxType, TRXTYPE_SERVICE_CREATE) == 0)
        {
            if (pushPendingReversals() == false)
            {
                logWarnEx(currentTrxType, lastPanDigit, "Reversal still pending, not starting the next %s", appData.trxType);
                pthread_mutex_lock(&lockFeigTrx);
                canRunTransaction = false;
                sendStatusMessageToClient(STATUS_REVERSAL_PENDING);
                changeAppState(APP_STATUS_READY);
                displayLight(LED_ST_APP_STARTED);
                pthread_mutex_unlock(&lockFeigTrx);
                continue;
            }
        }

        logInfoEx(currentTrxType, lastPanDigit, "Going to run the transaction");
        displayLight(LED_ST_AWAITING_CARD_SUCCESS);

        amount_authorized_bin = appData.amountAuthorizedBin;
        changeAppState(APP_STATUS_AWAIT_CARD);
        resetTransactionData();
        endWriteCardWait(); // no card is waiting for write_card at the start of a transaction
        isWaitingForFirstEvent = true;

        updateServiceType(appData.trxTypeBin, appData.currencyCode,
                          appData.PRMAcqKeyIndex, appData.serviceBalanceLimit);

        populateTrxDetails(amount_authorized_bin);

        // Perform the actual transaction process
        void *data = NULL;
        size_t dataLen = 0;
        uint8_t outcome[EMVCO_MAX_OUTCOME_LENGTH * 2] = {0};
        uint8_t onlineResponse[EMVCO_MAX_ONLINE_RESPONSE_LENGTH] = {0};
        size_t onlineResponseLen = sizeof(onlineResponse);
        size_t outcome_len = sizeof(outcome);
        struct tlv *tlv_pre_outcome_tmp = NULL;
        struct tlv *tlv_outcome_tmp = NULL;
        struct tlv *tlv = NULL;

        logDataEx(currentTrxType, lastPanDigit, "Amount = %llu,%02llu Currency Code : %0llu",
                  amount_authorized_bin / 100,
                  amount_authorized_bin % 100,
                  appData.currCodeBin);

        logDataEx(currentTrxType, lastPanDigit, "Doing pre processing ...");
        bool isPreprocessFailed = false;

        rc = generatePreProcessData(&data, &dataLen);
        if (rc)
        {
            // Do not exit the thread, otherwise no further search card will ever be processed
            logWarnEx(currentTrxType, lastPanDigit, "Preprocess data generation failed");
            free(data);
            data = NULL;
            isPreprocessFailed = true;
            goto next;
        }

        rc = fetpf_ep_preprocess(fetpf, data, dataLen, outcome, &outcome_len);
        free(data);
        data = NULL;

        if (rc != FETPF_RC_OK)
        {
            logErrorEx("L3-App", "FeigPreProcess", "fetpf_ep_preprocess failed with rc:  %d, aborting this transaction", rc);
            isPreprocessFailed = true;
            goto next;
        }

        tlv_parse(outcome, outcome_len, &tlv_pre_outcome_tmp);
        tlv_outcome_tmp = tlv_find(tlv_pre_outcome_tmp, FEIG_ID_OUTCOME);
        tlv_free(tlv_pre_outcome_tmp);

        if (NULL != tlv_outcome_tmp)
        {
            processOutcome(outcome, outcome_len);
            goto next;
        }

        logDataEx(currentTrxType, lastPanDigit, "Preprocess success, now going to poll for the card");
        memset(outcome, 0, sizeof(outcome));
        outcome_len = sizeof(outcome);

        tlv = buildTransactionTlv();
        rc = serializeTlv(tlv, &data, &dataLen);
        if (rc)
        {
            goto next;
        }
        tlv_free(tlv);
        tlv = NULL;

        // --- Shutdown check before blocking SDK call ---
        if (shutdown_requested)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Shutdown requested before card polling, aborting transaction");
            goto cleanup;
        }

        int timeOut = appData.searchTimeout;

        if (appData.searchMode == SEARCH_MODE_LOOP)
        {
            timeOut = 30 * 1000;
        }

        logInfoEx(currentTrxType, lastPanDigit, "Waiting for the card in the reader \n");
        logInfoEx(currentTrxType, lastPanDigit, "Search time out : %d milli seconds", timeOut);

        if (appConfig.isTimingEnabled)
        {
            long long start = getCurrentSeconds();
            logTimeWarnData("Before invoking the fetpf_ep_transaction : %lld", start);
        }

        // --- Shutdown check after blocking SDK call returns ---
        if (shutdown_requested)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Shutdown requested after card polling, aborting transaction");
            goto cleanup;
        }

        rc = fetpf_ep_transaction(fetpf, data, dataLen, outcome, &outcome_len,
                                  onlineResponse, &onlineResponseLen, timeOut, &fetpfCallBacks);

        logInfoEx(currentTrxType, lastPanDigit, "Result of Transaction : %d", rc);
        trxEndTime = getCurrentSeconds();
        if (appConfig.isTimingEnabled)
        {
            logTimeWarnData("Transaction api completed : %lld", trxEndTime);
            logTimeWarnData("Time taken by kernel to complete the api : %lld", (trxEndTime - deEndEvent));
            logTimeWarnData("After feig completion : %lld", getCurrentSeconds());
        }

        if (rc != 0 && outcome_len == 0 && checkIsInSecondTap() == true)
        {
            handleSecondTapNotPresented();
        }
        else
        {
            handleTransactionCompletion(outcome, outcome_len);
        }

        free(data);
        data = NULL;

        // Only for debug printing
        processOutcome(outcome, outcome_len);
        logInfoEx(currentTrxType, lastPanDigit, "Completed count : %d", index++);
        safe_strcpy(currentTrxType, sizeof(currentTrxType), "");
        safe_strcpy(lastPanDigit, sizeof(lastPanDigit), "");

    next:
        pthread_mutex_lock(&lockFeigTrx);

        if (appData.searchMode == SEARCH_MODE_SINGLE || retVal == EXIT_FAILURE || isPreprocessFailed)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Thread stop requested, so setting the value of not to run txn");
            canRunTransaction = false;
            logInfoEx(currentTrxType, lastPanDigit, "Setting app status to Ready now");
            changeAppState(APP_STATUS_READY);
            displayLight(LED_ST_APP_STARTED);
        }
        else if (canRunTransaction == false)
        {
            logInfoEx(currentTrxType, lastPanDigit, "Cancel requested, so not running the transaction.");
            changeAppState(APP_STATUS_READY);
            displayLight(LED_ST_APP_STARTED);
        }
        else
        {
            logInfoEx(currentTrxType, lastPanDigit, "Going to wait for another card");
        }

        if (appConfig.isTimingEnabled)
        {
            clearTimeLogData();
            initTimeLogData();
        }

        if (DEVICE_STATUS == STATUS_OFFLINE)
        {
            logDataEx(currentTrxType, lastPanDigit, "Device status is offline in feigtransaction. sending message");
            sendDeviceOfflineMessage();
        }

        pthread_mutex_unlock(&lockFeigTrx);
        isWaitingForFirstEvent = false;
        continue;

    cleanup:
        free(data);
        data = NULL;
        isWaitingForFirstEvent = false;
        pthread_mutex_lock(&lockFeigTrx);
        canRunTransaction = false;
        changeAppState(APP_STATUS_READY);
        displayLight(LED_ST_APP_STARTED);
        pthread_mutex_unlock(&lockFeigTrx);
        break;
    }

    logErrorEx(currentTrxType, lastPanDigit, "processTransaction thread exiting, freeing resources");

    if (NULL != fetpf)
    {
        fetpf_free(fetpf);
        fetpf = NULL;
    }

    pkcs11_free(&crypto);
    return (void *)retVal;
}

int closed_loop_card_found(struct fetpf *client,
                           uint64_t tech, const void *in_data, size_t in_data_len,
                           void *out_data, size_t *out_data_len)
{
    /*
    memcpy(out_data, FETPF_PROCEED_DONE_WITHOUT_CARD_REMOVAL,
        sizeof(FETPF_PROCEED_DONE_WITHOUT_CARD_REMOVAL) - 1);
    *out_data_len = sizeof(FETPF_PROCEED_DONE_WITHOUT_CARD_REMOVAL) - 1;
    */
    (void)client;
    fprintf(stderr, "%s() called\n", __func__);

    *out_data_len = 6;
    /* Set new value to tell FETPF that card_found callback is needed again*/
    printf("\t++++ FETPF_PROCEED_TRY_NEXT_WITH_CARD_FOUND_CB_AT_EVERY_RETRY_LOCAL ++++\n");

    memcpy(out_data, FETPF_PROCEED_TRY_NEXT_WITH_CARD_FOUND_CB_AT_EVERY_RETRY_LOCAL, 6);

    return FETPF_RC_OK;
}

int callBackFinalOutcome(struct fetpf *client, const void *outcome,
                         size_t outcome_len, const void *online_response, size_t online_response_len,
                         void *out_data, size_t *out_data_len)
{
    (void)client;
    (void)online_response;
    (void)online_response_len;
    (void)out_data;
    logDataEx(currentTrxType, lastPanDigit, "%s() called this time", __func__);

    // The transaction is over, no card is waiting for write_card any more
    endWriteCardWait();

    processOutcome(outcome, outcome_len);

    if (appConfig.autoReadCard)
    {
        *out_data_len = 14;
        logDataEx(currentTrxType, lastPanDigit, "Auto read card is set");
        memcpy(out_data, FETPF_PROCEED_RESTART_WITH_CARD_RESET, 14);
    }
    else
    {
        logDataEx(currentTrxType, lastPanDigit, "Auto read card is NOT set");
        *out_data_len = 6;
        memcpy(out_data, FETPF_PROCEED_DONE_WITH_CARD_REMOVAL, 6);
    }
    return FETPF_RC_OK;
}

/**
 * Update amount, trx type, trx bin, processing code of
 * current transaction
 **/
void populateTrxDetails(uint64_t amount_authorized_bin)
{
    currentTxnData.amount = amount_authorized_bin;
    currentTxnData.trxTypeBin = appData.trxTypeBin;
    char sAmount[13];
    convertAmount(currentTxnData.amount, sAmount);
    safe_strcpy(currentTxnData.sAmount, sizeof(currentTxnData.sAmount), sAmount);
    safe_strcpy(currentTxnData.trxType, sizeof(currentTxnData.trxType), appData.trxType);

    if (appData.isCheckDateAvailable)
        safe_strcpy(currentTxnData.checkDate, sizeof(currentTxnData.checkDate), appData.checkDate);

    if (currentTxnData.trxTypeBin == 0x00)
        safe_strcpy(currentTxnData.processingCode, sizeof(currentTxnData.processingCode), "000000");
    if (currentTxnData.trxTypeBin == 0x83) // Service Create
        safe_strcpy(currentTxnData.processingCode, sizeof(currentTxnData.processingCode), "830000");
    if (currentTxnData.trxTypeBin == 0x31) // Balance Inquiry
        safe_strcpy(currentTxnData.processingCode, sizeof(currentTxnData.processingCode), "310000");
    if (currentTxnData.trxTypeBin == 0x29) // Balance Update
        safe_strcpy(currentTxnData.processingCode, sizeof(currentTxnData.processingCode), "840000");
    if (currentTxnData.trxTypeBin == 0x28) // Money Add
        safe_strcpy(currentTxnData.processingCode, sizeof(currentTxnData.processingCode), "820000");

    currentTxnData.txnCounter = appData.transactionCounter;
    char stan[7];
    snprintf(stan, 7, "%06ld", currentTxnData.txnCounter);
    logDataEx(currentTrxType, lastPanDigit, "Stan : %s", stan);
    safe_strcpy(currentTxnData.stan, sizeof(currentTxnData.stan), stan);
    safe_strcpy(currentTxnData.moneyAddTrxType, sizeof(currentTxnData.moneyAddTrxType), appData.moneyAddTrxType);
    safe_strcpy(currentTxnData.moneyAddRRN, sizeof(currentTxnData.moneyAddRRN), appData.moneyAddRRN);
    safe_strcpy(currentTxnData.moneyAddTid, sizeof(currentTxnData.moneyAddTid), appData.moneyAddTid);
    safe_strcpy(currentTxnData.sourceTxnId, sizeof(currentTxnData.sourceTxnId), appData.sourceTxnId);
}

/**
 * Read the limit from the config file and used for validation
 * when the write amount is received
 **/
/*
void readAndStoreLimit(void *config, size_t configLen)
{
    struct tlv *tlv_outcome = NULL;
    tlv_parse(config, configLen, &tlv_outcome);
    struct tlv *tlvData = tlv_deep_find(tlv_outcome, FEIG_ID_EP_READER_CONTACTLESS_TRANSACTION_LIMIT);
    uint8_t buffer[6];
    size_t bufferLen = sizeof(buffer);
    char limitStr[13] = "";
    bufferLen = sizeof(buffer);
    memset(buffer, 0x00, sizeof(buffer));
    tlv_encode_value(tlvData, buffer, &bufferLen);
    for (int i = 0; i < bufferLen; i++)
    {
        char temp[3];
        sprintf(temp, "%02X", ((uint8_t *)buffer)[i]);
        safe_strcat(limitStr, temp);
    }

    logDataEx(currentTrxType, lastPanDigit, "Contactless limit string : %s", limitStr);
    appConfig.contactlessLimit = strtol(limitStr, NULL, 10);

    logDataEx(currentTrxType, lastPanDigit, "Contactless Limit : %llu.%02llu", appConfig.contactlessLimit/100, appConfig.contactlessLimit % 100);
}
*/

/**
 * Read the cvm limit from the config file and used for validation
 * once the write amount is received
 **/
/*
void readAndStoreCVMLimit(void *config, size_t configLen)
{
    struct tlv *tlv_outcome = NULL;
    tlv_parse(config, configLen, &tlv_outcome);
    struct tlv *tlvData = tlv_deep_find(tlv_outcome, FEIG_ID_EP_READER_CVM_REQUIRED_LIMIT);
    uint8_t cvmBuffer[6];
    size_t bufferLen = sizeof(cvmBuffer);
    char cvmLimitStr[13] = "";
    bufferLen = sizeof(cvmBuffer);
    memset(cvmBuffer, 0x00, sizeof(cvmBuffer));
    tlv_encode_value(tlvData, cvmBuffer, &bufferLen);
    for (int i = 0; i < bufferLen; i++)
    {
        char data[3];
        sprintf(data, "%02X", ((uint8_t *)cvmBuffer)[i]);
        safe_strcat(cvmLimitStr, data);
    }
    cvmLimitStr[12] = '\0';

    logDataEx(currentTrxType, lastPanDigit, "CVM Limit String : %s", cvmLimitStr);

    appConfig.cvmLimit = strtol(cvmLimitStr, NULL, 10);
    logDataEx(currentTrxType, lastPanDigit, "CVM Limit : %llu.%02llu", appConfig.cvmLimit/100, appConfig.cvmLimit % 100);
}
*/

/**
 * Read the floor limit from the config file and used for validation
 * once the write amount is received
 **/
/*
void readAndStoreFloorLimit(void *config, size_t configLen)
{
    struct tlv *tlv_outcome = NULL;
    tlv_parse(config, configLen, &tlv_outcome);
    struct tlv *tlvData = tlv_deep_find(tlv_outcome, EMV_TERMINAL_FLOOR_LIMT);
    uint8_t floorBuffer[3];
    size_t bufferLen = sizeof(floorBuffer);
    char floorLimitStr[9] = "";
    bufferLen = sizeof(floorBuffer);
    memset(floorBuffer, 0x00, sizeof(floorBuffer));
    tlv_encode_value(tlvData, floorBuffer, &bufferLen);
    for (int i = 0; i < bufferLen; i++)
    {
        char data[3];
        sprintf(data, "%02X", ((uint8_t *)floorBuffer)[i]);
        safe_strcat(floorLimitStr, data);
    }
    floorLimitStr[8] = '\0';
    logDataEx(currentTrxType, lastPanDigit, "Floor limit string : %s", floorLimitStr);
    //safe_strcpy(floorLimitStr, "00004E20");
    safe_strcpy(floorLimitStr, "00030D40");
    logDataEx(currentTrxType, lastPanDigit, "Floor limit string : %s", floorLimitStr);

    appConfig.floorLimit = strtol(floorLimitStr, NULL, 16);
    logDataEx(currentTrxType, lastPanDigit, "Terminal Floor Limit : %llu.%02llu", appConfig.floorLimit/100, appConfig.floorLimit % 100);
}
*/

/**
 * Data exchange event from kernel
 **/
int callBackDataExchange(struct fetpf *client,
                         const void *source, size_t source_len,
                         const void *request, size_t request_len,
                         void *reply, size_t *reply_len)
{
    uint8_t kid[8] = {0};
    size_t kid_sz = 0;
    uint8_t df_name[16] = {0};
    size_t df_name_sz = 0;
    long long startEvent = getCurrentSeconds();

    if (isWaitingForFirstEvent)
    {
        startTrxTime = startEvent;
        deEvent = startEvent;
        isWaitingForFirstEvent = false;
        incrementTransactionCounter();
    }
    else
    {
        deEvent = startEvent;
    }

    if (appConfig.isTimingEnabled)
    {
        if (isWaitingForFirstEvent)
        {
            logTimeWarnData("Data Exchange, Card Detected : %lld", startEvent);
        }
        else
        {
            logTimeWarnData("Time taken by kernel for the call back event : %lld", (startEvent - deEndEvent));
            logTimeWarnData("Data Exchange, Start : %lld", startEvent);
        }
    }

    if (source && (source_len > 0))
    {
        struct tlv *tlv_source = NULL;
        tlv_parse_ex(source, source_len, 0, &tlv_source);

        struct tlv *tlv_kid = tlv_find(tlv_source, FEIG_ID_EP_KERNEL_ID);
        if (tlv_kid)
        {
            kid_sz = sizeof(kid);
            tlv_encode_value(tlv_kid, kid, &kid_sz);
        }

        struct tlv *tlv_fci = tlv_find(tlv_source, FEIG_ID_EP_FCI_CONTAINER);
        if (tlv_fci)
        {
            uint8_t d1[255] = {0};
            size_t t1 = sizeof(d1);
            char d1_str[(2 * t1) + 1];
            tlv_encode_value(tlv_fci, d1, &t1);
            logDataEx(currentTrxType, lastPanDigit, "%s(): Source: Kernel ID: %s",
                      __func__, libtlv_bin_to_hex(d1, t1, d1_str));
        }

        struct tlv *tlv_df_name = tlv_find(tlv_source, EMV_ID_DF_NAME);
        if (tlv_df_name)
        {
            df_name_sz = sizeof(df_name);
            tlv_encode_value(tlv_df_name, df_name, &df_name_sz);
        }

        if (kid_sz > 0)
        {
            char kid_str[(2 * kid_sz) + 1];
            logDataEx(currentTrxType, lastPanDigit, "%s(): Source: Kernel ID: %s",
                      __func__, libtlv_bin_to_hex(kid, kid_sz, kid_str));
        }

        if (df_name_sz > 0)
        {
            char df_name_str[(2 * df_name_sz) + 1];
            logDataEx(currentTrxType, lastPanDigit, "%s(): Source: DF-Name %s",
                      __func__, libtlv_bin_to_hex(df_name, df_name_sz, df_name_str));

            safe_strncpy(currentTxnData.aid, sizeof(currentTxnData.aid), df_name_str, (2 * df_name_sz) + 1);
        }

        tlv_free(tlv_source);
    }

    logInfoEx(currentTrxType, lastPanDigit, "Kernel id : %02x", kid[0]);

    // Rupay kernel
    if (kid[0] == 0x0D)
    {
        bool isRepeatedCard = (currentTxnData.cardPresentedSent && isSecondTap == false);
        if (isRepeatedCard)
        {
            // Do not return EMVCO_RC_FAIL here: the kernel would only skip the service and
            // approve a plain payment. The service handlers decline it through the kernel.
            logErrorEx(currentTrxType, lastPanDigit, "ALREADY CARD PRESENTED, card is tapped again in the same transaction, it will be declined");
        }

        currentTxnData.isRupayTxn = true;
        logDataEx(currentTrxType, lastPanDigit, "Rupay card detected");
        if (!isRepeatedCard)
            currentTxnData = updateTransactionDateTime(currentTxnData);
        int rc = handleDataExchange(client, request, request_len, reply, reply_len);
        long long endEvent = getCurrentSeconds();
        if (appConfig.isTimingEnabled)
        {
            logTimeWarnData("Data Exchange, time taken by kernel to complete : %lld", (endEvent - deAzCompletedTime));
            logTimeWarnData("Data Exchange Completed : %lld\n", endEvent);
            logTimeWarnData("Data Exchange time took : %lld\n", (endEvent - startEvent));
        }
        deEndEvent = endEvent;

        return rc;
    }
    else
    {
        logErrorEx(currentTrxType, lastPanDigit, "Unsupported card");
        return EMVCO_RC_FAIL;
    }
}

/**
 * Online request event from kernel
 **/
int callBackOnlineRequest(struct fetpf *client,
                          const void *outcome, size_t outcome_len,
                          void *response, size_t *response_len,
                          void *out_data, size_t *out_data_len)
{
    (void)client;
    (void)out_data;
    int rc = 0;
    *out_data_len = 0;
    logDataEx(currentTrxType, lastPanDigit, "%s() called\n", __func__);

    // logHexData("Online outcome : ", outcome, outcome_len);
    // processOutcome(outcome, outcome_len);
    if (currentTxnData.isRupayTxn == false && appConfig.enableAbt == true)
    {
        logDataEx(currentTrxType, lastPanDigit, "This is a ABT transaction so no online required");
        *response_len = 0;
        return rc;
    }

    rc = handle_online_request(outcome, outcome_len, (uint8_t *)response, response_len);
    setSecondTap();
    return rc;
}

/**
 * Handle the online request with host
 **/
int handle_online_request(const void *outcome, size_t outcome_len,
                          uint8_t *response, size_t *response_len)
{
    logInfoEx(currentTrxType, lastPanDigit, "Sending online data to host");
    long long startOnlineReqTime = getCurrentSeconds();
    logTimeWarnData("Inititating online request calculations : %lld", startOnlineReqTime);

    struct tlv *tlv_obj = NULL;
    struct tlv *tlv_outcome = NULL;
    uint8_t buffer[4 * 1024];
    size_t buffer_len = sizeof(buffer);

    // Parse the out come received
    int rc = tlv_parse(outcome, outcome_len, &tlv_outcome);

    // Retrieve the ICC Data
    tlv_obj = tlv_find(tlv_get_child(tlv_outcome), FEIG_ID_OUTCOME_DATA_RECORD);
    buffer_len = sizeof(buffer);
    memset(buffer, 0x00, sizeof(buffer));
    rc = tlv_encode_value(tlv_obj, buffer, &buffer_len);

    removeIccTags(buffer, buffer_len);

    // byteToHex(buffer, buffer_len, currentTxnData.iccData);
    // currentTxnData.iccDataLen = buffer_len * 2;

    // logDataEx(currentTrxType, lastPanDigit, "ICC Data : %s", currentTxnData.iccData);
    // logDataEx(currentTrxType, lastPanDigit, "ICC Data Len : %d", currentTxnData.iccDataLen);

    // To get the card expiry from the ICC Data
    // populateCardExpiry(buffer, buffer_len);

    // Get the track 2 data from ICC and remove F padding
    struct tlv *tlv_data_record = NULL;
    rc = tlv_parse(buffer, buffer_len, &tlv_data_record);
    tlv_obj = tlv_find(tlv_data_record, EMV_ID_TRACK2_EQUIVALENT_DATA);
    if (tlv_obj != NULL)
    {
        char track2[40];
        buffer_len = sizeof(buffer);
        tlv_encode_value(tlv_obj, buffer, &buffer_len);
        byteToHex(buffer, buffer_len, track2);
        char *updatedTrack2 = removeTrack2FPadding(track2, buffer_len * 2);
        safe_strcpy(currentTxnData.plainTrack2, sizeof(currentTxnData.plainTrack2), updatedTrack2);
        currentTxnData.plainTrack2[strlen(updatedTrack2)] = '\0';
        free(updatedTrack2);
        // logDataEx(currentTrxType, lastPanDigit, "Plain Track 2 received : %s", currentTxnData.plainTrack2); // TODO : Remove
        // logDataEx(currentTrxType, lastPanDigit, "Plain Track 2 len : %d", strlen(currentTxnData.plainTrack2));
    }

    // tlv_free(tlv_obj);
    tlv_free(tlv_data_record);
    tlv_free(tlv_outcome);

    logDataEx(currentTrxType, lastPanDigit, "Local Transaction Counter : %ld", currentTxnData.txnCounter);
    logDataEx(currentTrxType, lastPanDigit, "Batch counter : %ld", appData.batchCounter);
    currentTxnData.isImmedOnline = true;

    generateOrderId();
    logDataEx(currentTrxType, lastPanDigit, "Order id of txn data : %s", currentTxnData.orderId);
    // encryptPanTrack2ExpDate();

    // Save the txn to db
    safe_strcpy(currentTxnData.txnStatus, sizeof(currentTxnData.txnStatus), STATUS_PENDING);
    logDataEx(currentTrxType, lastPanDigit, "Already generated txn id : %s", currentTxnData.transactionId);
    // char *transactionId = malloc(UUID_STR_LEN);
    // generateUUID(transactionId);
    // logInfoEx(currentTrxType, lastPanDigit, "Unique Transaction Id : %s", transactionId);
    // safe_strcpy(currentTxnData.transactionId, transactionId);
    // free(transactionId);

    if (strcmp(currentTxnData.trxType, TRXTYPE_BALANCE_UPDATE) == 0)
    {
        performHostBalanceUpdate(currentTxnData, appData.batchCounter, response, response_len);

        // if (!appConfig.useAirtelHost)
        // {
        //     logDataEx(currentTrxType, lastPanDigit, "Balance update, generating mac for paytm");
        //     generateMacBalanceUpdate(currentTxnData);
        //     createTxnDataForOnline(currentTxnData);
        //     long long endTime = getCurrentSeconds();
        //     logTimeWarnData("Calculation completed : %lld", endTime);
        //     logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));
        //     performHostUpdate(currentTxnData, appData.batchCounter, response, response_len, BALANCE_UPDATE);
        // }

        // else
        // {
        //     logDataEx(currentTrxType, lastPanDigit, "Balance update, generating for airtel");
        //     createTxnDataForOnline(currentTxnData);
        //     long long endTime = getCurrentSeconds();
        //     logTimeWarnData("Calculation completed : %lld", endTime);
        //     logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));
        //     logDataEx(currentTrxType, lastPanDigit, "Going to perform airtel balance update");
        //     performAirtelHostUpdate(currentTxnData, appData.batchCounter, response, response_len, BALANCE_UPDATE);
        // }
    }

    if (strcmp(currentTxnData.trxType, TRXTYPE_SERVICE_CREATE) == 0)
    {
        performHostServiceCreate(currentTxnData, appData.batchCounter, response, response_len);
        //     if (!appConfig.useAirtelHost)
        //     {
        //         logDataEx(currentTrxType, lastPanDigit, "Service create, generating mac");
        //         generateMacServiceCreation(currentTxnData);
        //         createTxnDataForOnline(currentTxnData);

        //         long long endTime = getCurrentSeconds();
        //         logTimeWarnData("Calculation completed : %lld", endTime);
        //         logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));

        //         performHostUpdate(currentTxnData, appData.batchCounter, response, response_len, SERVICE_CREATION);
        //     }
        //     else
        //     {
        //         logDataEx(currentTrxType, lastPanDigit, "Service Create, generating for airtel");
        //         createTxnDataForOnline(currentTxnData);
        //         long long endTime = getCurrentSeconds();
        //         logTimeWarnData("Calculation completed : %lld", endTime);
        //         logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));
        //         logDataEx(currentTrxType, lastPanDigit, "Going to perform airtel service create");
        //         performAirtelHostUpdate(currentTxnData, appData.batchCounter, response, response_len, SERVICE_CREATION);
        //     }
    }

    if (strcmp(currentTxnData.trxType, TRXTYPE_MONEY_ADD) == 0)
    {
        performHostMoneyAdd(currentTxnData, appData.batchCounter, response, response_len);
        //     if (!appConfig.useAirtelHost)
        //     {
        //         logDataEx(currentTrxType, lastPanDigit, "Money add, generating mac");
        //         generateMacMoneyAdd(currentTxnData);
        //         createTxnDataForOnline(currentTxnData);
        //         long long endTime = getCurrentSeconds();
        //         logTimeWarnData("Calculation completed : %lld", endTime);
        //         logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));

        //         performHostUpdate(currentTxnData, appData.batchCounter, response, response_len, MONEY_ADD);
        //     }
        //     else
        //     {
        //         logDataEx(currentTrxType, lastPanDigit, "Money Add, generating for airtel");
        //         createTxnDataForOnline(currentTxnData);
        //         long long endTime = getCurrentSeconds();
        //         logTimeWarnData("Calculation completed : %lld", endTime);
        //         logTimeWarnData("Time took for preparation : %lld", (endTime - startOnlineReqTime));
        //         logDataEx(currentTrxType, lastPanDigit, "Going to perform airtel Money Add");
        //         performAirtelHostUpdate(currentTxnData, appData.batchCounter, response, response_len, MONEY_ADD);
        //     }
    }

    logDataEx(currentTrxType, lastPanDigit, "Sending responses back to kernel");

    long long t1 = getCurrentSeconds();
    logTimeWarnData("Sending the data back to kernel : %lld", t1);

    return rc;
}

/**
 * Generate the pre process data used for the transaction
 **/
int generatePreProcessData(void **preData, size_t *preDataLen)
{
    uint64_t trx_type = 0;
    int rc = 0;
    struct tlv *tlv = NULL;
    void *data = NULL;
    size_t dataLen = 0;

    logDataEx(currentTrxType, lastPanDigit, "Transaction type in Pre Process : %02X", appData.trxTypeBin);

    rc = libtlv_bcd_to_u64(&appData.trxTypeBin, sizeof(appData.trxTypeBin), &trx_type);
    if (rc)
    {
        logErrorEx(currentTrxType, lastPanDigit, "Failure in converting trx type to u64");
        return EXIT_FAILURE;
    }

    uint64_t amoutBin = appData.amountAuthorizedBin;
    // If money add dont set the amount at start
    // It is set in rupay service
    if (appData.trxTypeBin == 0x028)
    {
        logDataEx(currentTrxType, lastPanDigit, "Transaction type is purchase so setting the amount as 0");
        amoutBin = 0;
    }

    tlv = buildPreprocessTlv(trx_type,
                             amoutBin,
                             0,
                             appData.currCodeBin,
                             0x02);

    rc = serializeTlv(tlv, &data, &dataLen);
    if (rc)
    {
        if (tlv)
        {
            tlv_free(tlv);
        }

        if (data)
        {
            free(data);
        }
        return EXIT_FAILURE;
    }
    tlv_free(tlv);
    tlv = NULL;

    *preData = data;
    *preDataLen = dataLen;
    return EXIT_SUCCESS;
}

/**
 * Call back track 2 event received from kernel, where the encrypted PAN
 * or the plain track2 is received
 **/
void callBacktrack2(struct fetpf *client, const void *track2Tlv, size_t track_len)
{
    (void)client;
    logDataEx(currentTrxType, lastPanDigit, "%s() called", __func__);

    const uint8_t *data = (uint8_t *)track2Tlv;
    logDataEx(currentTrxType, lastPanDigit, "Track 2 Length : %d", track_len);

    uint8_t dataBuffer[100];
    size_t dataBufferLen = sizeof(dataBuffer);
    char track2Data[40];
    struct tlv *tlv_track2_outcome;
    tlv_parse(data, track_len, &tlv_track2_outcome);
    struct tlv *tlv_track2 = tlv_find(tlv_track2_outcome, EMV_TRACK2);
    dataBufferLen = sizeof(dataBuffer);
    memset(dataBuffer, 0x00, sizeof(dataBuffer));
    tlv_encode_value(tlv_track2, dataBuffer, &dataBufferLen);
    byteToHex(dataBuffer, dataBufferLen, track2Data);
    logDataEx(currentTrxType, lastPanDigit, "Track 2 Parsed and received : %s", track2Data);
    tlv_free(tlv_track2_outcome);

    // Log only: warn when the card that finished the transaction is not the card that was presented
    if (currentTxnData.isRupayTxn && currentTxnData.plainPan[0] != '\0')
    {
        size_t presentedLen = strcspn(currentTxnData.plainPan, "Ff");
        size_t track2PanLen = strcspn(track2Data, "Dd=");
        if (presentedLen != track2PanLen ||
            strncmp(currentTxnData.plainPan, track2Data, presentedLen) != 0)
        {
            const char *presentedLast4 = presentedLen >= 4 ? currentTxnData.plainPan + presentedLen - 4 : currentTxnData.plainPan;
            const char *track2Last4 = track2PanLen >= 4 ? track2Data + track2PanLen - 4 : track2Data;
            logWarnEx(currentTrxType, lastPanDigit,
                      "CARD MISMATCH: card in field ends with %.4s, card presented ends with %.4s, transaction id : %s",
                      track2Last4, presentedLast4, currentTxnData.transactionId);
        }
    }

    if (strcmp(currentTxnData.trxType, TRXTYPE_BALANCE_UPDATE) == 0 ||
        strcmp(currentTxnData.trxType, TRXTYPE_SERVICE_CREATE) == 0 ||
        strcmp(currentTxnData.trxType, TRXTYPE_MONEY_ADD) == 0)
    {
        logDataEx(currentTrxType, lastPanDigit, "Transaction type is balance update / Service create, so performing track 2 encryption");
        unsigned char ksn[10];
        char hex[256], hex2[100];
        // logDataEx(currentTrxType, lastPanDigit, "Plain Track 2 : %s", track2); // TODO Remove
        // logDataEx(currentTrxType, lastPanDigit, "Track 2 len : %d", strlen(track2));

        char track2WithTag[50];
        safe_strcpy(track2WithTag, sizeof(track2WithTag), "57");
        char track2HexLen[12];
        sprintf(track2HexLen, "%02X", strlen(track2Data) / 2);
        // logDataEx(currentTrxType, lastPanDigit, "Hex length of Track 2 : %s", track2HexLen);
        safe_strcat(track2WithTag, sizeof(track2WithTag), track2HexLen);
        safe_strcat(track2WithTag, sizeof(track2WithTag), track2Data);

        // logDataEx(currentTrxType, lastPanDigit, "Input Track2 : %s", track2WithTag);
        // logDataEx(currentTrxType, lastPanDigit, "Input track 2 len : %d", strlen(track2WithTag));

        encryptPan(track2WithTag, ksn, hex);
        logDataEx(currentTrxType, lastPanDigit, "Result : %s", hex);
        byteToHex(ksn, 10, hex2);
        logDataEx(currentTrxType, lastPanDigit, "KSN Received : %s", hex2);
        logDataEx(currentTrxType, lastPanDigit, "KSN Len : %d", strlen(hex2));
        safe_strcpy(currentTxnData.ksn, sizeof(currentTxnData.ksn), "00000000000000000000");
        safe_strcat(currentTxnData.ksn, sizeof(currentTxnData.ksn), hex2);
        logDataEx(currentTrxType, lastPanDigit, "TXN Data KSN Value : %s", currentTxnData.ksn);
        logDataEx(currentTrxType, lastPanDigit, "TXN Data KSN Len : %d", strlen(currentTxnData.ksn));

        safe_strcpy(currentTxnData.track2Enc, sizeof(currentTxnData.track2Enc), hex);
        logDataEx(currentTrxType, lastPanDigit, "TXN Track2 Encrypted Value : %s", currentTxnData.track2Enc);
        logDataEx(currentTrxType, lastPanDigit, "TXN Track2 Encrypted Len : %d", strlen(currentTxnData.track2Enc));
    }
    else
    {
        logDataEx(currentTrxType, lastPanDigit, "Transaction is not balance update / service create, so no Track 2 encryption required");
    }

    char *updatedTrack2 = removeTrack2FPadding(track2Data, dataBufferLen * 2);
    safe_strcpy(currentTxnData.plainTrack2, sizeof(currentTxnData.plainTrack2), updatedTrack2);
    currentTxnData.plainTrack2[strlen(updatedTrack2)] = '\0';
    free(updatedTrack2);

    if (currentTxnData.isRupayTxn == false && appConfig.enableAbt == true)
    {
        logDataEx(currentTrxType, lastPanDigit, "Its an ABT on callback track 2, so generating token");
        logDataEx(currentTrxType, lastPanDigit, "Plain track 2 after F removed : %s", currentTxnData.plainTrack2);
        // safe_strcpy(currentTxnData.token, currentTxnData.plainTrack2);

        int plainTrack2Len = strlen(currentTxnData.plainTrack2);
        logDataEx(currentTrxType, lastPanDigit, "Plain Track 2 length to be used: %d", plainTrack2Len);

        char plainTrack2[plainTrack2Len];
        memset(plainTrack2, 0, plainTrack2Len);
        safe_strcpy(plainTrack2, sizeof(plainTrack2), currentTxnData.plainTrack2);

        logDataEx(currentTrxType, lastPanDigit, "Plain Track 2 received : %s", plainTrack2);
        logDataEx(currentTrxType, lastPanDigit, "Plain text track 2 len : %d", strlen(plainTrack2));

        char *delimiter = strchr(currentTxnData.plainTrack2, 'D');
        size_t len;

        if (delimiter != NULL)
        {
            len = delimiter - currentTxnData.plainTrack2;
        }
        else
        {
            // If 'D' not found, take full string (bounded)
            len = strnlen(currentTxnData.plainTrack2, 20);
        }

        if (len > 20)
            len = 20;

        safe_strncpy(currentTxnData.maskPan,
                     sizeof(currentTxnData.maskPan),
                     currentTxnData.plainTrack2,
                     len);
        safe_strncpy(currentTxnData.plainPan,
                     sizeof(currentTxnData.plainPan),
                     currentTxnData.plainTrack2,
                     len);

        // logDataEx(currentTrxType, lastPanDigit, "Plain pan : %s", currentTxnData.plainPan);

        logDataEx(currentTrxType, lastPanDigit, "Its abt transaction so generating transaction id here");
        char *transactionId = malloc(UUID_STR_LEN);
        generateUUID(transactionId);
        logInfoEx(currentTrxType, lastPanDigit, "Unique Transaction Id generated : %s", transactionId);
        safe_strcpy(currentTxnData.transactionId, sizeof(currentTxnData.transactionId), transactionId);
        free(transactionId);

        char sha[65];
        generatePanToken(currentTxnData.plainPan, plainTrack2, sha);
        logDataEx(currentTrxType, lastPanDigit, "SHA Generated for Pan : %s\n", sha);
        safe_strcpy(currentTxnData.token, sizeof(currentTxnData.token), sha);
    }

    if (appConfig.isDebugEnabled != 1)
    {
        return;
    }

    /*
    const uint8_t *data = (uint8_t *)track2;
    logDataEx(currentTrxType, lastPanDigit, "\t+++++++++++++ Track 2 Data ++++++++++++++");
    logDataEx(currentTrxType, lastPanDigit, "\tTrack 2 Data (len: %zu):\t", track_len);
    for (int i = 0; i < track_len; i++)
    {
        printf("%02X", data[i]);
    }
    printf("\n");
    logDataEx(currentTrxType, lastPanDigit, "\n+++++++++++++++++++++++++++++++++++++++\n");
    */
}

/**
 * Cancel event from kernel
 **/
int callBackSurrender(struct fetpf *client)
{
    (void)client;
    logDataEx(currentTrxType, lastPanDigit, "Cancelling the polling, due to timeout");
    if (currentTxnData.cardPresentedSent == true)
    {
        sendCardRemovedMessage();
    }
    return FETPF_RC_CANCEL;
}

/**
 * Read the emv configuration file
 **/
int readEmvConfig(const char *path, void **config, size_t *configLen)
{
    int fd;
    struct stat st;
    int rc = 0;

    fd = open(path, O_RDONLY);
    if (fd < 0)
    {
        fprintf(stderr, "config file open(%s) failed: %m\n", path);
        return fd;
    }

    do
    {
        void *buf;
        size_t len;

        rc = fstat(fd, &st);
        if (rc < 0)
        {
            fprintf(stderr, "config file stat() failed: %m\n");
            break;
        }
        len = st.st_size;

        buf = malloc(len + 1);
        if (!buf)
        {
            fprintf(stderr, "malloc failed\n");
            rc = -1;
            break;
        }

        rc = read(fd, buf, len);
        if (rc != (int)len)
        {
            if (rc < 0)
                fprintf(stderr, "config file read() failed: %m\n");
            else
                fprintf(stderr, "config file read() incomplete\n");
            rc = -1;
            free(buf);
            break;
        }

        if (!memcmp(path + strlen(path) - 4, ".txt", 4))
        {
            ((char *)buf)[len] = 0; /* 0 termination in case of ascii */
            /* path ends with .txt - assumed to be hex (ASCII) */
            size_t bin_len = len;
            void *bin_buf = malloc(bin_len);

            if (!bin_buf)
            {
                fprintf(stderr, "malloc failed\n");
                rc = -1;
                free(buf);
                break;
            }
            if (!libtlv_hex_to_bin((char *)buf, bin_buf, &bin_len))
            {
                fprintf(stderr, "libtlv_hex_to_bin failed\n");
                rc = -1;
                free(buf);
                free(bin_buf);
                break;
            }
            free(buf);
            buf = bin_buf;
            len = bin_len;
        }

        *config = buf;
        *configLen = len;
        rc = 0;
    } while (0);

    close(fd);

    return rc;
}
