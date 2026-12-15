#ifndef COMMANDMANAGER_H
#define COMMANDMANAGER_H

/**
 * Search Card structure, that is received from the Client
 **/
struct searchcard
{
    char mode[20];
    char trxtype[20];
    int timeout;
    int amountAvailable; // whether the amount is provided at start
    char amount[13];     // Used for Balance Update and amount at start
    char serviceId[10];  // used for service creation
    int isServiceBlock;
    bool isCheckDateAvailable; // if true then perform date check
    char checkDate[11];        // For date checking
};

/**
 * Write card structure that is received from the client
 **/
struct writecard
{
    char amount[13];
    char serviceData[200];
};

/**
 * Fetch data structure that is received from client
 **/
struct fetchData
{
    int fetchid;
    int maxrecords;
    char mode[20];
    bool isOnline;
};

struct abtFetchData
{
    int skipRecords;
    int maxrecords;
    char mode[20];
};

struct moneyAddData
{
    char trxMode[3];
    char sourceTxnId[50];
    char moneyAddTid[9];
    char moneyAddRRn[13];
};

/**
 * For changing the time
 **/
struct timeData
{
    char time[17];
};

/**
 * For verify terminal data
 */
struct verifyTerminal
{
    char tid[50];
    char mid[50];
};

struct keyData
{
    char label[100];
    bool isBdk;
};

struct changeIpData
{
    char ipMode[100];
    char dns[100];
    char dns2[100];
    char dns3[100];
    char dns4[100];
    char searchDomain[100];
    char ipAddress[20];
    char netmask[20];
    char gateway[20];
};

struct changeLogMode
{
    char logMode[20];
};

struct downloadFile
{
    char fileName[200];
};

struct deleteFile
{
    char fileName[200];
};

struct gateOpen
{
    bool status;
};

struct diskSpace
{
    char path[200];
};

/**
 * Base message structure that is received from client
 **/
struct message
{
    char cmd[30];
    struct searchcard sCard;
    struct writecard wCard;
    struct fetchData fData;
    struct timeData tData;
    struct moneyAddData mData;
    struct verifyTerminal vData;
    struct changeIpData ipData;
    struct changeLogMode logData;
    struct keyData kData;
    struct downloadFile dData;
    struct deleteFile delFileData;
    struct gateOpen gateOpenData;
    struct abtFetchData abtFetch;
    struct diskSpace dSpace;
};

/**
 * To parse the message and convert the json to the structure
 **/
struct message parseMessage(const char *data);

/**
 * Handle the message received from client and generate response
 **/
char *handleClientMessage(const char *data);

/**
 * To handle the search card
 **/
char *handleSearchCard(struct message reqMessage);

/**
 * Perform the stop of the search card
 **/
void stopCardSearch();

/**
 * Generate the get config message
 **/
char *buildGetConfigMessage();

/**
 * Perform the reboot
 **/
int performReboot();

/**
 * Change the app state and do the notification to client
 **/
void changeAppState(enum app_status status);

/**
 * Send a status message (e.g. STATUS_REVERSAL_PENDING) to the client socket and serial port
 **/
void sendStatusMessageToClient(const char *status);

/**
 * To handle message for fetch commands
 */
char *handleClientFetchMessage(const char *data);

/**
 * Write card hand-off between the socket thread and the transaction thread.
 * A write_card is accepted only while a card is waiting for it, so a late
 * write_card can never be applied to the next card.
 **/
void beginWriteCardWait(void);
void endWriteCardWait(void);
int takeWriteCardCommand(char *amount, size_t amountSize,
                         char *serviceData, size_t serviceDataSize,
                         int *hasServiceData);

/**
 * To check whether its a valid txn mode
 */
bool isValidTrxMode(const char mode[20]);

#endif