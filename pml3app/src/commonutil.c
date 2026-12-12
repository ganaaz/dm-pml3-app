#define _GNU_SOURCE

#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <ctype.h>
#include <inttypes.h>
#include <uuid/uuid.h>
#include <libpay/tlv.h>
#include <pthread.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <unistd.h>
#include <stdio.h>
#include <fcntl.h>
#include <errno.h>
#include <libgen.h>
#include <sys/stat.h>
#include <openssl/hmac.h>
#include <sys/statvfs.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <errno.h>
#include <signal.h>
#include <execinfo.h>
#include <ucontext.h>

#include <feig/fetrm.h>
#include <feig/leds.h>
#include <feig/buzzer.h>

#include "include/commonutil.h"
#include "include/config.h"
#include "include/logutil.h"
#include "include/appcodes.h"
#include "include/commandmanager.h"

extern struct applicationData appData;
extern struct applicationConfig appConfig;
extern pthread_mutex_t lock;
extern struct transactionData currentTxnData;
extern struct serviceMetadata *selectedService;

volatile __sig_atomic_t reboot_requested = 0;
volatile __sig_atomic_t shutdown_requested = 0;

mode_t allPerm = S_IRUSR | S_IWUSR | S_IRGRP; // 0640 — owner rw, group r

/**
 * To handle the signals
 **/
void signalCallbackHandler(int signum)
{
    logErrorEx("L3-App", "Util", "Caught signal %d\n", signum);
    displayLight(LED_ST_APP_EXITING);
    shutdown_requested = 1;
    // exit(signum);
}

#define CRASH_LOG_FILE "crash.log"
#define CRASH_BT_MAX_FRAMES 64
#define CRASH_ALT_STACK_SIZE (64 * 1024)

static unsigned char crashAltStack[CRASH_ALT_STACK_SIZE];

static void crashSignalHandler(int signum, siginfo_t *info, void *ucontextPtr)
{
    ucontext_t *uc = (ucontext_t *)ucontextPtr;
    void *pc = NULL;
    void *lr = NULL;
#if defined(__arm__)
    if (uc != NULL)
    {
        pc = (void *)uc->uc_mcontext.arm_pc;
        lr = (void *)uc->uc_mcontext.arm_lr;
    }
#endif

    const char *signame = "UNKNOWN";
    switch (signum)
    {
    case SIGSEGV:
        signame = "SIGSEGV";
        break;
    case SIGBUS:
        signame = "SIGBUS";
        break;
    case SIGABRT:
        signame = "SIGABRT";
        break;
    case SIGFPE:
        signame = "SIGFPE";
        break;
    case SIGILL:
        signame = "SIGILL";
        break;
    }

    void *frames[CRASH_BT_MAX_FRAMES];
    int frameCount = backtrace(frames, CRASH_BT_MAX_FRAMES);

    int fd = open(CRASH_LOG_FILE, O_CREAT | O_WRONLY | O_APPEND, allPerm);
    if (fd < 0)
        fd = STDERR_FILENO;

    char msg[256];
    int len = snprintf(msg, sizeof(msg),
                       "\n=== Crash: signal %d (%s), pc %p, lr %p, fault addr %p, pid %d, thread %lu, frames %d ===\n",
                       signum, signame, pc, lr, info != NULL ? info->si_addr : NULL,
                       (int)getpid(), (unsigned long)pthread_self(), frameCount);
    if (len > 0)
        write(fd, msg, (size_t)len);

    backtrace_symbols_fd(frames, frameCount, fd);

    if (fd != STDERR_FILENO)
        close(fd);

    raise(signum);
}

void installCrashHandler(void)
{
    stack_t altStack;
    altStack.ss_sp = crashAltStack;
    altStack.ss_size = sizeof(crashAltStack);
    altStack.ss_flags = 0;
    sigaltstack(&altStack, NULL);

    // glibc's backtrace() can lazily dlopen unwind support on its first
    // call; do that now instead of inside the signal handler.
    void *warmup[1];
    backtrace(warmup, 1);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crashSignalHandler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);

    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
}

void printDiskMemory()
{
    // Memory: parse /proc/meminfo
    FILE *memFile = fopen("/proc/meminfo", "r");
    if (memFile)
    {
        long memTotal = 0, memFree = 0, memAvailable = 0, buffers = 0, cached = 0;
        char line[1024];
        while (fgets(line, sizeof(line), memFile))
        {
            sscanf(line, "MemTotal: %ld kB", &memTotal);
            sscanf(line, "MemFree: %ld kB", &memFree);
            sscanf(line, "MemAvailable: %ld kB", &memAvailable);
            sscanf(line, "Buffers: %ld kB", &buffers);
            sscanf(line, "Cached: %ld kB", &cached);
        }
        fclose(memFile);
        long memUsed = memTotal - memFree - buffers - cached;
        logErrorEx("L3-App", "Util", "Memory Status - Total: %ld kB | Used: %ld kB | Free: %ld kB | Available: %ld kB",
                   memTotal, memUsed, memFree, memAvailable);
    }
    else
    {
        logErrorEx("L3-App", "Util", "Memory Status - Failed to open /proc/meminfo");
    }

    // Disk: use statvfs on the root filesystem (or adjust path as needed)
    struct statvfs diskStat;
    if (statvfs("/", &diskStat) == 0)
    {
        unsigned long long diskTotal = (unsigned long long)diskStat.f_blocks * diskStat.f_frsize;
        unsigned long long diskFree = (unsigned long long)diskStat.f_bfree * diskStat.f_frsize;
        unsigned long long diskAvail = (unsigned long long)diskStat.f_bavail * diskStat.f_frsize;
        unsigned long long diskUsed = diskTotal - diskFree;
        logErrorEx("L3-App", "Util", "Disk Status /  - Total: %llu MB | Used: %llu MB | Free: %llu MB | Available: %llu MB",
                   diskTotal / (1024 * 1024), diskUsed / (1024 * 1024),
                   diskFree / (1024 * 1024), diskAvail / (1024 * 1024));
    }
    else
    {
        logErrorEx("L3-App", "Util", "Disk Status - statvfs() failed");
    }

    if (statvfs("/home", &diskStat) == 0)
    {
        unsigned long long diskTotal = (unsigned long long)diskStat.f_blocks * diskStat.f_frsize;
        unsigned long long diskFree = (unsigned long long)diskStat.f_bfree * diskStat.f_frsize;
        unsigned long long diskAvail = (unsigned long long)diskStat.f_bavail * diskStat.f_frsize;
        unsigned long long diskUsed = diskTotal - diskFree;
        logErrorEx("L3-App", "Util", "Disk Status /home  - Total: %llu MB | Used: %llu MB | Free: %llu MB | Available: %llu MB",
                   diskTotal / (1024 * 1024), diskUsed / (1024 * 1024),
                   diskFree / (1024 * 1024), diskAvail / (1024 * 1024));
    }
    else
    {
        logErrorEx("L3-App", "Util", "Disk Status - statvfs() failed");
    }

    if (statvfs("/home/app3", &diskStat) == 0)
    {
        unsigned long long diskTotal = (unsigned long long)diskStat.f_blocks * diskStat.f_frsize;
        unsigned long long diskFree = (unsigned long long)diskStat.f_bfree * diskStat.f_frsize;
        unsigned long long diskAvail = (unsigned long long)diskStat.f_bavail * diskStat.f_frsize;
        unsigned long long diskUsed = diskTotal - diskFree;
        logErrorEx("L3-App", "Util", "Disk Status /home/app3  - Total: %llu MB | Used: %llu MB | Free: %llu MB | Available: %llu MB",
                   diskTotal / (1024 * 1024), diskUsed / (1024 * 1024),
                   diskFree / (1024 * 1024), diskAvail / (1024 * 1024));
    }
    else
    {
        logErrorEx("L3-App", "Util", "Disk Status - statvfs() failed");
    }
}

void safe_strncpy(char *dest, size_t dest_size, const char *src, size_t len)
{
    if (dest == NULL || src == NULL || dest_size == 0)
        return;

    size_t copy_len = len < dest_size - 1 ? len : dest_size - 1;

    memcpy(dest, src, copy_len);
    dest[copy_len] = '\0';
}

void safe_strcpy(char *dest, size_t dest_size, const char *src)
{
    if (dest == NULL || src == NULL || dest_size == 0)
        return;

    size_t copy_len = strlen(src);

    if (copy_len >= dest_size)
        copy_len = dest_size - 1;

    memcpy(dest, src, copy_len);
    dest[copy_len] = '\0';
}

void safe_strcat(char *dest, size_t dest_size, const char *src)
{
    if (dest == NULL || src == NULL || dest_size == 0)
        return;

    size_t dest_len = strlen(dest);

    if (dest_len >= dest_size - 1)
        return; // no space left

    size_t copy_len = strlen(src);

    if (copy_len > dest_size - dest_len - 1)
        copy_len = dest_size - dest_len - 1;

    memcpy(dest + dest_len, src, copy_len);
    dest[dest_len + copy_len] = '\0';
}

void safe_strncat(char *dest, size_t dest_size, const char *src, size_t n)
{
    if (dest == NULL || src == NULL || dest_size == 0)
        return;

    size_t dest_len = strlen(dest);

    if (dest_len >= dest_size - 1)
        return; // no space left

    size_t copy_len = n;

    if (copy_len > dest_size - dest_len - 1)
        copy_len = dest_size - dest_len - 1;

    memcpy(dest + dest_len, src, copy_len);
    dest[dest_len + copy_len] = '\0';
}

/**
 * To read a file data.
 * The size is taken from the opened file handle, and *outLen is set to the
 * number of bytes actually read. Callers must use *outLen (not a fresh size
 * lookup), since the file may keep growing (e.g. the live log file).
 */
unsigned char *readFile(const char fileName[], size_t *outLen)
{
    if (outLen)
        *outLen = 0;

    FILE *file = fopen(fileName, "rb");
    if (!file)
    {
        logErrorEx("L3-App", "Util", "readFile: failed to open %s", fileName);
        return NULL;
    }

    struct stat st;
    if (fstat(fileno(file), &st) != 0 || st.st_size <= 0)
    {
        fclose(file);
        logErrorEx("L3-App", "Util", "readFile: invalid file size for %s", fileName);
        return NULL;
    }

    size_t size = (size_t)st.st_size;
    unsigned char *data = malloc(size);
    if (!data)
    {
        fclose(file);
        logErrorEx("L3-App", "Util", "readFile: malloc failed for size %zu", size);
        return NULL;
    }

    size_t n = fread(data, 1, size, file);
    fclose(file);

    if (n == 0)
    {
        free(data);
        logErrorEx("L3-App", "Util", "readFile: no data read from %s", fileName);
        return NULL;
    }

    if (outLen)
        *outLen = n;

    logDataEx("L3-App", "Util", "Read Done, bytes read : %zu", n);
    return data;
}

/**
 * to find the size of the file
 */
long int findSize(const char fileName[])
{
    // opening the file in read mode
    FILE *fp = fopen(fileName, "r");

    // checking if the file exist or not
    if (fp == NULL)
    {
        logErrorEx("L3-App", "Util", "File Not Found!");
        return -1;
    }

    fseek(fp, 0L, SEEK_END);

    // calculating the size of the file
    long int res = ftell(fp);

    // closing the file
    fclose(fp);

    return res;
}

/**
 * Convert byte to hex
 **/
void byteToHex(const unsigned char *data, size_t dataLen, char *output)
{
    int j = 0;
    for (j = 0; j < dataLen; j++)
    {
        output[2 * j] = (data[j] >> 4) + 48;
        output[2 * j + 1] = (data[j] & 15) + 48;

        if (output[2 * j] > 57)
        {
            output[2 * j] += 7;
        }

        if (output[2 * j + 1] > 57)
        {
            output[2 * j + 1] += 7;
        }
    }

    output[2 * j] = '\0';
}

/**
 * Convert data to upper and update the same data
 **/
void toUpper(char *data)
{
    for (int i = 0; data[i] != '\0'; i++)
    {
        if (data[i] >= 'a' && data[i] <= 'z')
        {
            data[i] = data[i] - 32;
        }
    }
}

void getLocalIP(char *ip, size_t ip_size)
{
    safe_strcpy(ip, ip_size, "");

    struct ifaddrs *ifas = NULL;
    if (getifaddrs(&ifas) != 0)
    {
        printf("getLocalIP: getifaddrs failed: %s\n", strerror(errno));
        return;
    }

    for (struct ifaddrs *ifa = ifas; ifa != NULL; ifa = ifa->ifa_next)
    {
        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        if (strcmp(ifa->ifa_name, "eth0") != 0)
            continue;
        inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip, ip_size);
        break;
    }

    freeifaddrs(ifas);
}

/**
 * To get the device id
 */
void getDeviceId(char *deviceId)
{
    uint32_t device_id;
    fetrm_get_devid(&device_id);
    snprintf(deviceId, 9, "%08" PRIX32, device_id);
}

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY);
    if (in < 0)
    {
        logErrorEx("L3-App", "Util", "copy_file: open src failed: %s", strerror(errno));
        return -1;
    }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0640);
    if (out < 0)
    {
        logErrorEx("L3-App", "Util", "copy_file: open dst failed: %s", strerror(errno));
        close(in);
        return -1;
    }
    char buf[4096];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
    {
        if (write(out, buf, (size_t)n) != n)
        {
            logErrorEx("L3-App", "Util", "copy_file: write failed");
            close(in);
            close(out);
            return -1;
        }
    }
    close(in);
    close(out);
    return (n < 0) ? -1 : 0;
}

/**
 * To create the network interface file and copy it
 */
void createAndCopyNetworkInterfaceFile(struct message reqMessage)
{
    FILE *networkFile = fopen("interfaces", "w+");
    if (networkFile == NULL)
    {
        logErrorEx("L3-App", "Util", "createAndCopyNetworkInterfaceFile: fopen failed");
        return;
    }
    bool isValid = false;
    logInfoEx("L3-App", "", "Generating ip interface file");
    if (strcmp(reqMessage.ipData.ipMode, IP_MODE_DYNAMIC) == 0)
    {
        logInfoEx("L3-App", "", "Generating file for dynamic ip");
        isValid = true;
        fprintf(networkFile, "auto lo\n");
        fprintf(networkFile, "iface lo inet loopback\n");
        fprintf(networkFile, "\n");
        fprintf(networkFile, "auto eth0\n");
        fprintf(networkFile, "iface eth0 inet manual\n");
        fprintf(networkFile, "	pre-up /sbin/udhcpc -b -p /var/run/udhcpc.eth0.pid -i eth0 -s /root/etc/network/default.script\n");
        fprintf(networkFile, "\n");
    }
    else if (strcmp(reqMessage.ipData.ipMode, IP_MODE_STATIC) == 0)
    {
        logInfoEx("L3-App", "", "Generating file for static ip");
        isValid = true;
        fprintf(networkFile, "auto lo\n");
        fprintf(networkFile, "iface lo inet loopback\n");
        fprintf(networkFile, "\n");
        fprintf(networkFile, "auto eth0\n");
        fprintf(networkFile, "iface eth0 inet static\n");
        fprintf(networkFile, " address %s\n", reqMessage.ipData.ipAddress);
        fprintf(networkFile, " netmask %s\n", reqMessage.ipData.netmask);
        fprintf(networkFile, " gateway %s\n", reqMessage.ipData.gateway);
        fprintf(networkFile, "\n");
    }
    fclose(networkFile);

    if (isValid)
    {
        logInfoEx("L3-App", "", "Copying the interface file to /root/etc/network/interfaces");
        copy_file("interfaces", "/root/etc/network/interfaces");
        chmod("/root/etc/network/interfaces", allPerm);
        logInfoEx("L3-App", "", "Permission updated to rwx all");
        logInfoEx("L3-App", "", "Copy Done");
    }
    else
    {
        logWarnEx("L3-App", "", "Invalid ip mode, nothing changed");
    }
}

/**
 * to create and copy resolve file
 */
void createAndCopyResolvFile(struct message reqMessage)
{
    if (strlen(reqMessage.ipData.dns) != 0 || strlen(reqMessage.ipData.searchDomain) != 0)
    {
        logInfoEx("L3-App", "", "DNS / Search domain data is available, so copying to resolve.conf");
        FILE *resolveFile = fopen("resolv.conf", "w+");
        if (resolveFile == NULL)
        {
            logErrorEx("L3-App", "Util", "createAndCopyResolvFile: fopen failed");
            return;
        }
        if (strlen(reqMessage.ipData.searchDomain) != 0)
        {
            fprintf(resolveFile, "search %s\n", reqMessage.ipData.searchDomain);
        }

        if (strlen(reqMessage.ipData.dns) != 0)
        {
            fprintf(resolveFile, "nameserver %s\n", reqMessage.ipData.dns);
        }

        if (strlen(reqMessage.ipData.dns2) != 0)
        {
            fprintf(resolveFile, "nameserver %s\n", reqMessage.ipData.dns2);
        }

        if (strlen(reqMessage.ipData.dns3) != 0)
        {
            fprintf(resolveFile, "nameserver %s\n", reqMessage.ipData.dns3);
        }

        if (strlen(reqMessage.ipData.dns4) != 0)
        {
            fprintf(resolveFile, "nameserver %s\n", reqMessage.ipData.dns4);
        }

        fprintf(resolveFile, "\n");
        fclose(resolveFile);

        logInfoEx("L3-App", "", "Copying the resolve.conf file to /root/etc/resolv.conf");
        copy_file("resolv.conf", "/root/etc/resolv.conf");
        chmod("/root/etc/resolv.conf", allPerm);
        logInfoEx("L3-App", "", "Permission updated to rwx all");
        logInfoEx("L3-App", "", "Copy Done");
    }
    else
    {
        logWarnEx("L3-App", "", "First dns is empty or search domain is empty, nothing changed");
    }
}

/**
 * To get the days from Jan 1 2020
 */
int getDaysFromJan12020()
{
    struct tm start_date = {0};
    start_date.tm_year = 2020 - 1900; // Year since 1900
    start_date.tm_mon = 0;            // January (0-11)
    start_date.tm_mday = 1;           // Day of the month (1-31)

    // Get the current date
    time_t now = time(NULL);
    struct tm *current_date = localtime(&now);

    // Calculate the number of days between the two dates
    int days = daysBetween(start_date, *current_date);
    return days;
}

/**
 * To get the dates between
 */
int daysBetween(struct tm start, struct tm end)
{
    time_t start_time = mktime(&start);
    time_t end_time = mktime(&end);
    double seconds = difftime(end_time, start_time);
    int days = seconds / (60 * 60 * 24);
    return days;
}

/**
 * Get the current time in seconds
 **/
long long getCurrentSeconds()
{
    struct timeval te;
    gettimeofday(&te, NULL);                                         // get current time
    long long milliseconds = te.tv_sec * 1000LL + te.tv_usec / 1000; // calculate milliseconds
    return milliseconds;
}

/**
 * To get the seconds since start of the day in local time
 */
long long getSecondsSinceStartOfDay()
{
    struct timeval te;
    gettimeofday(&te, NULL);
    time_t now = te.tv_sec;
    struct tm *local_time = localtime(&now);
    long long seconds_since_start_of_day = local_time->tm_hour * 3600 + local_time->tm_min * 60 + local_time->tm_sec;
    return seconds_since_start_of_day;
}

/**
 * Convert the amount to hex string of 12 characters
 **/
void convertAmount(uint64_t amount, char *output)
{
    uint8_t amountAuthorised_9F02[6] = {0};
    libtlv_u64_to_bcd(amount, amountAuthorised_9F02, sizeof(amountAuthorised_9F02));
    sprintf(output, "%02X%02X%02X%02X%02X%02X",
            amountAuthorised_9F02[0], amountAuthorised_9F02[1],
            amountAuthorised_9F02[2], amountAuthorised_9F02[3],
            amountAuthorised_9F02[4], amountAuthorised_9F02[5]);
}

/**
 * Update the time and date in the transaction object
 **/
struct transactionData updateTransactionDateTime(struct transactionData trxData)
{
    time_t rawTime = time(NULL);
    struct tm *ptm = localtime(&rawTime);
    int iYear = ptm->tm_year - 100;
    logDataEx("L3-App", "Util", "Year from time struct : %d", iYear);
    char year[5];
    snprintf(year, 5, "%d", 2000 + iYear);
    logDataEx("L3-App", "Util", "Current Year : %s", year);
    safe_strcpy(trxData.year, sizeof(trxData.year), year);
    strftime(trxData.time, sizeof(trxData.time), "%H%M%S", ptm);
    logDataEx("L3-App", "Util", "Transaction Time : %s", trxData.time);
    strftime(trxData.date, sizeof(trxData.date), "%m%d", ptm);
    logDataEx("L3-App", "Util", "Transaction Date : %s", trxData.date);

    struct tm *ptmGMT = gmtime(&rawTime);
    strftime(trxData.gmtTime, sizeof(trxData.gmtTime), "%Y-%m-%d %H:%M:%S GMT", ptmGMT);
    safe_strcat(trxData.gmtTime, sizeof(trxData.gmtTime), "\0");
    logDataEx("L3-App", "Util", "Transaction GMT Time : %s", trxData.gmtTime);

    strftime(trxData.acqTransactionId, sizeof(trxData.acqTransactionId), "%d%m%y%H%M%S", ptm);
    logDataEx("L3-App", "Util", "acqTransactionId : %s", trxData.acqTransactionId);
    logDataEx("L3-App", "Util", "Length : %d", strlen(trxData.acqTransactionId));

    char acqUniqueTxnId[21];
    safe_strcpy(acqUniqueTxnId, sizeof(acqUniqueTxnId), appConfig.deviceCode); // 10 digit

    char dateVal[11];
    strftime(dateVal, sizeof(dateVal), "%m%d%H%M%S", ptm);
    safe_strcat(acqUniqueTxnId, sizeof(acqUniqueTxnId), dateVal);

    safe_strcpy(trxData.acqUniqueTransactionId, sizeof(trxData.acqUniqueTransactionId), acqUniqueTxnId);

    logDataEx("L3-App", "Util", "acqUniqueTransactionId : %s", trxData.acqUniqueTransactionId);
    logDataEx("L3-App", "Util", "Length : %d", strlen(trxData.acqUniqueTransactionId));

    return trxData;
}

/**
 * To remove the ICC Track2 and Pan Tags
 * This will update the currentTxnData => iccData and iccDataLen
 * This will also update label and effective date
 */
void removeIccTags(uint8_t buffer[4096], size_t buffer_len)
{
    char iccData[4096];
    memset(iccData, 0, 4096);
    safe_strcpy(iccData, sizeof(iccData), "");

    struct tlv *tlvData = NULL;
    tlv_parse(buffer, buffer_len, &tlvData);
    struct tlv *tlv_attr = NULL;

    for (tlv_attr = tlvData; tlv_attr; tlv_attr = tlv_get_next(tlv_attr))
    {
        uint8_t tag[TLV_MAX_TAG_LENGTH];
        size_t tag_sz = sizeof(tag);
        tlv_encode_identifier(tlv_attr, tag, &tag_sz);
        size_t value_sz = 0;
        tlv_encode_value(tlv_attr, NULL, &value_sz);
        uint8_t *value = malloc(value_sz);
        if (!value)
            continue;
        tlv_encode_value(tlv_attr, value, &value_sz);

        if (tag[0] == 0x57 || tag[0] == 0x5A)
        {
            free(value);
            continue;
        }

        char temp[5];
        byteToHex(tag, tag_sz, temp);
        safe_strcat(iccData, sizeof(iccData), temp);
        char temp2[5];
        sprintf(temp2, "%02X", value_sz);
        safe_strcat(iccData, sizeof(iccData), temp2);
        char *temp3 = malloc(value_sz * 2 + 1);
        if (!temp3)
        {
            free(value);
            continue;
        }
        byteToHex(value, value_sz, temp3);
        safe_strcat(iccData, sizeof(iccData), temp3);

        if (tag[0] == 0x5F && tag[1] == 0x25)
        {
            safe_strcpy(currentTxnData.effectiveDate, sizeof(currentTxnData.effectiveDate), temp3);
        }
        free(temp3);
        free(value);
    }

    safe_strcpy(currentTxnData.iccData, sizeof(currentTxnData.iccData), iccData);
    logDataEx("L3-App", "Util", "ICC DATA : %s", currentTxnData.iccData);
    currentTxnData.iccDataLen = strlen(iccData);
    tlv_free(tlvData);
}

/**
 * Convert hex to byte data
 **/
int hexToByte(const char *hexData, unsigned char *output)
{
    size_t len = strlen(hexData);
    if (len % 2 != 0)
    {
        return -1;
    }

    size_t finalLen = len / 2;
    for (size_t inIdx = 0, outIdx = 0; outIdx < finalLen; inIdx += 2, outIdx++)
    {
        char hi = (char)toupper((unsigned char)hexData[inIdx]);
        char lo = (char)toupper((unsigned char)hexData[inIdx + 1]);
        bool hiOk = (hi >= '0' && hi <= '9') || (hi >= 'A' && hi <= 'F');
        bool loOk = (lo >= '0' && lo <= '9') || (lo >= 'A' && lo <= 'F');
        if (!hiOk || !loOk)
            return -1;
        output[outIdx] = (unsigned char)((hi % 32 + 9) % 25 * 16 + (lo % 32 + 9) % 25);
    }

    return 0;
}

/**
 * Check whether the minimum required firmware is installed
 **/
bool isMinimumFirmwareInstalled(void)
{
    char version[256] = {0};
    int rc = fetrm_get_firmware_string(version, sizeof(version));
    if (rc != 0)
    {
        fprintf(stderr, "Error getting firmware string\n");
        return false;
    }

    logInfoEx("L3-App", "", "Installed firmware: %s", version);

    uint8_t major = 0, minor = 0, feature = 0, rev = 0;
    rc = sscanf(version, "%*2s%" SCNx8 ".%" SCNx8 ".%" SCNx8 "-%*2s.%" SCNx8 "", &major, &minor, &feature, &rev);
    if (rc < 0)
    {
        fprintf(stderr, "Error getting version info from firmware string\n");
        return false;
    }

    uint32_t min_version = (0x02 << 24) + (0x01 << 16) + (0x00 << 8) + (0x32 << 0);
    uint32_t current_version = (major << 24) + (minor << 16) + (feature << 8) + (rev << 0);

    if (current_version < min_version)
    {
        fprintf(stderr, "Minimum firmware version xx02.01.00-xx.32-x-x required !\n");
        return false;
    }

    return true;
}

/**
 * New hitachi document narration data is of length only 30
 * To confirm and remove the uniqu trx id data
 */
void generateNarrationData(char *stationId, char *acqTrxId,
                           char *acqUniqueTrxId, char amount[13], char *narration, size_t narration_size)
{
    safe_strcpy(narration, narration_size, "EXT ");
    safe_strcat(narration, narration_size, appConfig.stationId);
    safe_strcat(narration, narration_size, " GLB DR ");
    char onlyAmount[5];
    memcpy(onlyAmount, &amount[8], 4);
    onlyAmount[4] = '\0';
    logDataEx("L3-App", "Util", "Only Amount : %s", onlyAmount);
    logDataEx("L3-App", "Util", "Only amount length : %d", strlen(onlyAmount));
    safe_strcat(narration, narration_size, onlyAmount);
    int len = strlen(narration);
    int max = 30 - len;
    for (int i = 0; i < max; i++)
    {
        safe_strcat(narration, narration_size, " ");
    }
    logDataEx("L3-App", "Util", "acqTrxId : %s", acqTrxId);
    logDataEx("L3-App", "Util", "acqUniqueTrxId : %s", acqUniqueTrxId);
    safe_strcat(narration, narration_size, acqTrxId);
    safe_strcat(narration, narration_size, acqUniqueTrxId);

    logDataEx("L3-App", "Util", "Narration data generated : %s", narration);
    logDataEx("L3-App", "Util", "Narration length : %d", strlen(narration));
}

/**
 * To generate the narration data
 **/
// void generateNarrationData(char *stationId, char *acqTrxId,
//                            char *acqUniqueTrxId, char amount[13], char *narration)
// {
//     // char narration[63];
//     safe_strcpy(narration, 63, "EXT ");
//     safe_strcat(narration, 63, appConfig.stationId);
//     safe_strcat(narration, 63, " GLB DR ");
//     char onlyAmount[5];
//     memcpy(onlyAmount, &amount[8], 4);
//     onlyAmount[4] = '\0';
//     logDataEx("L3-App", "Util", "Only Amount : %s", onlyAmount);
//     logDataEx("L3-App", "Util", "Only amount length : %d", strlen(onlyAmount));
//     safe_strcat(narration, 63, onlyAmount);
//     int len = strlen(narration);
//     int max = 30 - len;
//     for (int i = 0; i < max; i++)
//     {
//         safe_strcat(narration, 63, " ");
//     }
//     safe_strcat(narration, 63, acqTrxId);
//     safe_strcat(narration, 63, acqUniqueTrxId);

//     logDataEx("L3-App", "Util", "Narration data generated : %s", narration);
//     logDataEx("L3-App", "Util", "Narration length : %d", strlen(narration));
// }

/**
 * To check the required app files and ensure they have rw permission for
 * owner, group and others; fixes the permission if its not already set.
 **/
void ensureRequiredFilePermissions(void)
{
    // Note: this runs before log4c_init() so that log4crc itself is readable
    // by the time log4c tries to parse it, hence fprintf(stderr, ...) below
    // instead of logInfo/logError - logCategory is still NULL at this point.

    // logs/ isn't shipped with the app, unlike the other required paths, so create it if missing
    if (mkdir("logs", 0777) != 0 && errno != EEXIST)
        fprintf(stderr, "Failed to create logs directory: %s\n", strerror(errno));

    static const char *requiredPaths[] = {
        "trxdata-pml3.db",
        "abttrxdata.db",
        "trxarchive-pml3.db",
        "config/app_config.json",
        "config/app_data.json",
        "config/emv_config.json",
        "log4crc",
        "log4crc.debug",
        "log4crc.error",
        "log4crc.info",
        "l3start.sh",
        "runl3.sh",
        "autorun.sh",
        "l3_log_mode",
        "logs"};
    const mode_t rwAllMode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
    const mode_t rwxAllMode = rwAllMode | S_IXUSR | S_IXGRP | S_IXOTH;

    for (size_t i = 0; i < sizeof(requiredPaths) / sizeof(requiredPaths[0]); i++)
    {
        const char *path = requiredPaths[i];
        struct stat st;
        if (stat(path, &st) != 0)
        {
            fprintf(stderr, "Permission check skipped, path not found: %s\n", path);
            continue;
        }

        // Directories need the executable/search bit too, plain files just need rw
        mode_t requiredMode = S_ISDIR(st.st_mode) ? rwxAllMode : rwAllMode;
        if ((st.st_mode & requiredMode) != requiredMode)
        {
            if (chmod(path, st.st_mode | requiredMode) != 0)
                fprintf(stderr, "Failed to set permission for %s: %s\n", path, strerror(errno));
            else
                fprintf(stderr, "Updated permission on %s\n", path);
        }
    }
}

/**
 * Generate a unique UUID
 **/
void generateUUID(char uuidData[UUID_STR_LEN])
{
    uuid_t b;
    uuid_generate_time_safe(b);
    uuid_unparse_lower(b, uuidData);
}

/**
 * OrderId - 2022060921541300130810440488
    Break Up-year-2022(YYYY)
    date-0609(MMDD)
    time-215413(HHMMSS)
    invoiceNumber-001308
    tid-10440488
*/
void generateOrderId()
{
    logDataEx("L3-App", "Util", "Txn counter : %ld", currentTxnData.txnCounter);
    char orderId[29];

    safe_strcpy(orderId, sizeof(orderId), currentTxnData.year);
    safe_strcat(orderId, sizeof(orderId), currentTxnData.date);
    safe_strcat(orderId, sizeof(orderId), currentTxnData.time);
    safe_strcat(orderId, sizeof(orderId), currentTxnData.stan);
    safe_strcat(orderId, sizeof(orderId), appConfig.terminalId);

    safe_strcpy(currentTxnData.orderId, sizeof(currentTxnData.orderId), orderId);
    logDataEx("L3-App", "Util", "Order Id Generated : %s", currentTxnData.orderId);
    logDataEx("L3-App", "Util", "Order Id length : %d", strlen(currentTxnData.orderId));
}

/**
 * To delete a log file
 */
int deleteLogFile(struct message reqMessage)
{
    char nameBuf[256];
    strncpy(nameBuf, reqMessage.delFileData.fileName, sizeof(nameBuf) - 1);
    nameBuf[sizeof(nameBuf) - 1] = '\0';
    char *name = basename(nameBuf);

    if (strstr(name, "paytm.log") != NULL)
    {
        logDataEx("L3-App", "Util", "Paytm File name is valid : %s", name);
        if (remove(name) == 0)
            return 0;
        return -1;
    }

    if (strstr(name, "l3app.log") == NULL)
    {
        return -2;
    }
    logDataEx("L3-App", "Util", "Log File name is valid : %s", name);
    if (remove(name) == 0)
        return 0;
    return -1;
}

/**
 * Print the current inmemory transaction data for debug purpose
 **/
void printCurrentTxnData(struct transactionData trxData)
{
    logDataEx("L3-App", "Util", "=========================================");

    logDataEx("L3-App", "Util", "Current Transaction Data");
    logDataEx("L3-App", "Util", "Unique Id : %s", trxData.transactionId);
    logDataEx("L3-App", "Util", "Transaction Type : %s", trxData.trxType);
    logDataEx("L3-App", "Util", "Transaction Bin : %02X", trxData.trxTypeBin);
    logDataEx("L3-App", "Util", "Processing Code : %s", trxData.processingCode);
    logDataEx("L3-App", "Util", "Counter : %d", trxData.txnCounter);
    logDataEx("L3-App", "Util", "Stan : %s", trxData.stan);
    logDataEx("L3-App", "Util", "Amount String : %s", trxData.sAmount);
    logDataEx("L3-App", "Util", "Time : %s", trxData.time);
    logDataEx("L3-App", "Util", "Date : %s", trxData.date);
    logDataEx("L3-App", "Util", "Year : %s", trxData.year);
    logDataEx("L3-App", "Util", "AID : %s", trxData.aid);
    logDataEx("L3-App", "Util", "Masked PAN : %s", trxData.maskPan);
    logDataEx("L3-App", "Util", "Token : %s", trxData.token);
    logDataEx("L3-App", "Util", "Effective Date : %s", trxData.effectiveDate);
    logDataEx("L3-App", "Util", "Service Id : %s", trxData.serviceId);
    logDataEx("L3-App", "Util", "Service Index : %s", trxData.serviceIndex);
    logDataEx("L3-App", "Util", "Service Data : %s", trxData.serviceData);
    logDataEx("L3-App", "Util", "Service Control : %s", trxData.serviceControl);
    logDataEx("L3-App", "Util", "Service Balance : %s", trxData.serviceBalance);
    logDataEx("L3-App", "Util", "ICC Data : %s", trxData.iccData);
    logDataEx("L3-App", "Util", "ICC Data Len : %d", trxData.iccDataLen);
    logDataEx("L3-App", "Util", "KSN : %s", trxData.ksn);
    logDataEx("L3-App", "Util", "Track 2 Enc : %s", trxData.track2Enc);
    logDataEx("L3-App", "Util", "Pan Encypted : %s", trxData.panEncrypted);
    logDataEx("L3-App", "Util", "Exp Date Encypted : %s", trxData.expDateEnc);
    logDataEx("L3-App", "Util", "Mac Ksn : %s", trxData.macKsn);
    logDataEx("L3-App", "Util", "Mac : %s", trxData.mac);
    // logDataEx("L3-App", "Util", "Plain Pan : %s", trxData.plainPan); // TODO : Remove
    // logDataEx("L3-App", "Util", "Plain Exp Date : %s", trxData.plainExpDate); // TODO : Remove
    // logDataEx("L3-App", "Util", "Plain Track 2 : %s", trxData.plainTrack2); // TODO : Remove
    logDataEx("L3-App", "Util", "Order id : %s", trxData.orderId);
    logDataEx("L3-App", "Util", "Transaction Status : %s", trxData.txnStatus);
    logDataEx("L3-App", "Util", "Is Balance Update : %s", trxData.isImmedOnline ? "true" : "false");
    logDataEx("L3-App", "Util", "Is Service Creation : %s", trxData.isServiceCreation ? "true" : "false");
    logDataEx("L3-App", "Util", "Update Amount : %s", trxData.updatedAmount);
    logDataEx("L3-App", "Util", "Update Balance : %s", trxData.updatedBalance);
    logDataEx("L3-App", "Util", "Host Response : %s", trxData.hostResponseCode);
    logDataEx("L3-App", "Util", "Money Add Trx Type : %s", trxData.moneyAddTrxType);
    logDataEx("L3-App", "Util", "Money Add Trx RRN : %s", trxData.moneyAddRRN);
    logDataEx("L3-App", "Util", "Money Add Trx TID : %s", trxData.moneyAddTid);
    logDataEx("L3-App", "Util", "Check Date : %s", trxData.checkDate);
    logDataEx("L3-App", "Util", "Check Date Result : %d", trxData.checkDateResult);
    logDataEx("L3-App", "Util", "Trx Issue Detail : %s", trxData.trxIssueDetail);
    logDataEx("L3-App", "Util", "Is Card Present Sent : %s", trxData.cardPresentedSent ? "true" : "false");
    logDataEx("L3-App", "Util", "Is Rupay Txn : %s", trxData.isRupayTxn ? "true" : "false");
    logDataEx("L3-App", "Util", "Is Gate Open : %s", trxData.isGateOpen ? "true" : "false");
    logDataEx("L3-App", "Util", "GMT Time : %s", trxData.gmtTime);

    logDataEx("L3-App", "Util", "=========================================");
}

/**
 * Mask the pan and return the masked pan
 **/
const char *maskPan(const char *pan)
{
    int len = strlen(pan);

    // Step 1: Remove trailing 'F' if present
    char *cleanPan = NULL;
    if (len > 0 && pan[len - 1] == 'F')
    {
        cleanPan = (char *)malloc(len); // len instead of len+1 because last char removed
        memcpy(cleanPan, pan, len - 1);
        cleanPan[len - 1] = '\0';
        len = len - 1;
    }
    else
    {
        cleanPan = strdup(pan); // make a copy so we can use uniformly
    }

    // Step 2: Masking logic
    if (len < 5)
        return cleanPan;

    char *maskedPan = (char *)malloc(len + 1);
    memset(maskedPan, '*', len);
    maskedPan[len] = '\0';

    // First 6 characters
    if (len >= 6)
        memcpy(maskedPan, cleanPan, 6);

    // Last 4 characters
    if (len >= 10)
        memcpy(maskedPan + (len - 4), cleanPan + (len - 4), 4);

    free(cleanPan);
    return maskedPan;
}

/**
 * Do the mutex lock
 **/
void doLock()
{
    pthread_mutex_lock(&lock);
}

/**
 * Release the mutex lock
 **/
void doUnLock()
{
    pthread_mutex_unlock(&lock);
}

/**
 * Reset the transaction data after every txn
 **/
void resetTransactionData()
{
    logDataEx("L3-App", "Util", "Resetting the transaction data");
    resetSecondTap();
    selectedService = NULL;

    memset(currentTxnData.transactionId, 0, sizeof(currentTxnData.transactionId));
    memset(currentTxnData.trxType, 0, sizeof(currentTxnData.trxType));
    currentTxnData.trxTypeBin = 0;
    memset(currentTxnData.processingCode, 0, sizeof(currentTxnData.processingCode));
    currentTxnData.txnCounter = 0;
    memset(currentTxnData.stan, 0, sizeof(currentTxnData.stan));
    currentTxnData.amount = 0;
    memset(currentTxnData.sAmount, 0, sizeof(currentTxnData.sAmount));
    memset(currentTxnData.time, 0, sizeof(currentTxnData.time));
    memset(currentTxnData.date, 0, sizeof(currentTxnData.date));
    memset(currentTxnData.year, 0, sizeof(currentTxnData.year));
    memset(currentTxnData.aid, 0, sizeof(currentTxnData.aid));
    memset(currentTxnData.maskPan, 0, sizeof(currentTxnData.maskPan));
    memset(currentTxnData.token, 0, sizeof(currentTxnData.token));
    memset(currentTxnData.effectiveDate, 0, sizeof(currentTxnData.effectiveDate));
    memset(currentTxnData.serviceId, 0, sizeof(currentTxnData.serviceId));
    memset(currentTxnData.serviceIndex, 0, sizeof(currentTxnData.serviceIndex));
    memset(currentTxnData.serviceData, 0, sizeof(currentTxnData.serviceData));
    memset(currentTxnData.serviceControl, 0, sizeof(currentTxnData.serviceControl));
    memset(currentTxnData.serviceBalance, 0, sizeof(currentTxnData.serviceBalance));
    memset(currentTxnData.iccData, 0, sizeof(currentTxnData.iccData));
    currentTxnData.iccDataLen = 0;
    memset(currentTxnData.ksn, 0, sizeof(currentTxnData.ksn));
    memset(currentTxnData.track2Enc, 0, sizeof(currentTxnData.track2Enc));
    memset(currentTxnData.panEncrypted, 0, sizeof(currentTxnData.panEncrypted));
    memset(currentTxnData.expDateEnc, 0, sizeof(currentTxnData.expDateEnc));
    memset(currentTxnData.macKsn, 0, sizeof(currentTxnData.macKsn));
    memset(currentTxnData.mac, 0, sizeof(currentTxnData.mac));
    memset(currentTxnData.plainPan, 0, sizeof(currentTxnData.plainPan));
    memset(currentTxnData.plainExpDate, 0, sizeof(currentTxnData.plainExpDate));
    memset(currentTxnData.plainTrack2, 0, sizeof(currentTxnData.plainTrack2));
    memset(currentTxnData.orderId, 0, sizeof(currentTxnData.orderId));
    memset(currentTxnData.txnStatus, 0, sizeof(currentTxnData.txnStatus));
    currentTxnData.isImmedOnline = false;
    currentTxnData.isServiceCreation = false;
    memset(currentTxnData.updatedAmount, 0, sizeof(currentTxnData.updatedAmount));
    memset(currentTxnData.updatedBalance, 0, sizeof(currentTxnData.updatedBalance));
    memset(currentTxnData.hostResponseCode, 0, sizeof(currentTxnData.hostResponseCode));
    memset(currentTxnData.moneyAddTrxType, 0, sizeof(currentTxnData.moneyAddTrxType));
    memset(currentTxnData.moneyAddRRN, 0, sizeof(currentTxnData.moneyAddRRN));
    memset(currentTxnData.moneyAddTid, 0, sizeof(currentTxnData.moneyAddTid));
    memset(currentTxnData.checkDate, 0, sizeof(currentTxnData.checkDate));
    memset(currentTxnData.trxIssueDetail, 0, sizeof(currentTxnData.trxIssueDetail));
    currentTxnData.checkDateResult = 0;
    currentTxnData.cardPresentedSent = false;
    currentTxnData.isRupayTxn = false;
    currentTxnData.isGateOpen = false;
    memset(currentTxnData.gmtTime, 0, sizeof(currentTxnData.gmtTime));
    memset(currentTxnData.acqTransactionId, 0, sizeof(currentTxnData.acqTransactionId));
    memset(currentTxnData.acqUniqueTransactionId, 0, sizeof(currentTxnData.acqUniqueTransactionId));
    memset(currentTxnData.plainPanWithTag, 0, sizeof(currentTxnData.plainPanWithTag));

    logInfoEx("L3-App", "", "Transaction data reset successfully");
}

/**
 * To increment the transaction counter
 */
void incrementTransactionCounter()
{
    logDataEx("L3-App", "Util", "Incrementing transaction counter. Current : %d", appData.transactionCounter);
    // Increment the next and save
    appData.transactionCounter++;

    if (appData.transactionCounter > MAX_TXN_COUNTER)
    {
        logDataEx("L3-App", "Util", "Transaction counter is reset to 1 as the max is reached");
        appData.transactionCounter = 1;
    }

    writeAppData();
    logDataEx("L3-App", "Util", "Updated one : %d", appData.transactionCounter);
}

/**
 * Format the date time for sending to client
 */
void formatTransactionTime(struct transactionData trxData, char trxDate[20])
{
    safe_strcpy(trxDate, 20, trxData.year);
    safe_strcat(trxDate, 20, "-");
    safe_strncat(trxDate, 20, &trxData.date[0], 1);
    safe_strncat(trxDate, 20, &trxData.date[1], 1);
    safe_strcat(trxDate, 20, "-");
    safe_strncat(trxDate, 20, &trxData.date[2], 1);
    safe_strncat(trxDate, 20, &trxData.date[3], 1);
    safe_strcat(trxDate, 20, " ");
    safe_strncat(trxDate, 20, &trxData.time[0], 1);
    safe_strncat(trxDate, 20, &trxData.time[1], 1);
    safe_strcat(trxDate, 20, ":");
    safe_strncat(trxDate, 20, &trxData.time[2], 1);
    safe_strncat(trxDate, 20, &trxData.time[3], 1);
    safe_strcat(trxDate, 20, ":");
    safe_strncat(trxDate, 20, &trxData.time[4], 1);
    safe_strncat(trxDate, 20, &trxData.time[5], 1);
}

/**
 * Remove the track 2 padding
 **/
char *removeTrack2FPadding(const char *track2, int len)
{
    // logDataEx("L3-App", "Util", "Track 2 recevied : %s", track2);

    // count F padding in last
    int totalFPadding = 0;
    for (int i = len - 1; i >= 0; i--)
    {
        if (track2[i] == 'F')
        {
            totalFPadding++;
        }
        else
        {
            break;
        }
    }
    // logDataEx("L3-App", "Util", "Total F padding : %d", totalFPadding);
    int size = len - totalFPadding;
    char *updatedTrack2 = malloc(size + 1);

    for (int i = 0; i < size; i++)
    {
        updatedTrack2[i] = track2[i];
    }

    updatedTrack2[size] = '\0';

    // logDataEx("L3-App", "Util", "Updated Track 2 is : %s", updatedTrack2);
    return updatedTrack2;
}
/**
 * To display light based on the state
 */
void displayLight(const char *stateName)
{
    LEDDATA *ledData;
    bool found = false;

    for (int i = 0; i < appConfig.ledLength; i++)
    {
        if (strcmp(appConfig.ledDataList[i]->stateName, stateName) == 0)
        {
            ledData = appConfig.ledDataList[i];
            found = true;
        }
    }

    uint32_t ledValue = 0;

    leds_off(LEDS_LOGO | LEDS_GREEN0 | LEDS_GREEN1 | LEDS_GREEN2 | LEDS_GREEN3 | LEDS_YELLOW | LEDS_RED);

    if (found == false)
        return;

    if (strcmp(ledData->midLogo, "W") == 0)
        ledValue |= LEDS_LOGO;

    if (strcmp(ledData->led1, "G") == 0)
        ledValue |= LEDS_GREEN0;

    if (strcmp(ledData->led2, "G") == 0)
        ledValue |= LEDS_GREEN1;

    if (strcmp(ledData->led3, "G") == 0)
        ledValue |= LEDS_GREEN2;

    if (strcmp(ledData->led4, "G") == 0)
        ledValue |= LEDS_GREEN3;

    if (strcmp(ledData->led4, "R") == 0)
        ledValue |= LEDS_RED;

    leds_set(ledValue);
}

/**
 * Display sound and light in case of error
 **/
void makeBuzz()
{
    buzzer_beep(1000, 300);
}

/**
 * to make a beep sound
 */
void *makeBeep()
{
    buzzer_beep(1000, 300);
    pthread_exit(NULL);
    return NULL;
}

/**
 * To initiate a beep in thread
 */
void beepInThread()
{
    pthread_t beepThread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&beepThread, &attr, makeBeep, NULL);
    pthread_attr_destroy(&attr);
}

void generateSha(char *string, char outputBuffer[65])
{
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hashLen = 0;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, string, strlen(string));
    EVP_DigestFinal_ex(ctx, hash, &hashLen);
    EVP_MD_CTX_free(ctx);
    for (unsigned int i = 0; i < hashLen; i++)
    {
        sprintf(outputBuffer + (i * 2), "%02x", hash[i]);
    }
    outputBuffer[64] = 0;
}

void generatePanToken(const char *panNumber, const char *track2, char buffer[65])
{
    // doc : Hashing_SHA256_PAN_NCMC_Card.pdf
    // Identify the salt using service code and last 4 digits of pan
    char salt[8]; // last 4 digits of pan and 3 digits of service code

    // Identify the service code
    const char *found = strchr(track2, 'D');
    if (found == NULL)
    {
        logErrorEx("L3-App", "Util", "generatePanToken: no 'D' separator in track2");
        return;
    }
    int index = (int)(found - track2) + 5;
    int k = 0;
    for (int i = index; i < index + 3; i++)
    {
        salt[k] = track2[i];
        k++;
    }

    for (int i = strlen(panNumber) - 4; i < strlen(panNumber); i++)
    {
        salt[k] = panNumber[i];
        k++;
    }
    salt[7] = '\0';
    // logDataEx("L3-App", "Util", "Salt found : %s", salt);
    // logDataEx("L3-App", "Util", "Salt length : %d", strlen(salt));

    char data[200];
    safe_strcpy(data, sizeof(data), "");
    safe_strcat(data, sizeof(data), salt);
    safe_strcat(data, sizeof(data), panNumber);
    // logDataEx("L3-App", "Util", "Data for Sha %s", data);
    generateSha(data, buffer);
}

void string2hexString(const char *input, char *output, size_t output_size)
{
    size_t loop = 0;
    size_t i = 0;

    while (input[loop] != '\0' && i + 3 <= output_size)
    {
        snprintf((char *)(output + i), 3, "%02X", (unsigned char)input[loop]);
        loop += 1;
        i += 2;
    }
    output[i] = '\0';
}

/**
 * This will pad 0 to input and return the ouput data and length
 * Logic
 * - Check the length of input if not even add 0
 **/
void pad0MultipleOf8(const char *input, char *output, size_t output_size, int *outLen)
{
    logDataEx("L3-App", "Util", "Input data : %s", input);
    int inputLen = strlen(input);
    logDataEx("L3-App", "Util", "Input len : %d", inputLen);

    int evenAdd = (inputLen % 2 != 0) ? 1 : 0;
    logDataEx("L3-App", "Util", "Now even add : %d", evenAdd);

    int bLen = (inputLen + evenAdd) / 2;
    logDataEx("L3-App", "Util", "Byte length : %d", bLen);

    int bal = (bLen % 8 != 0) ? (8 - (bLen % 8)) * 2 : 0;
    logDataEx("L3-App", "Util", "Balance padding as per 8 byte len : %d", bal);
    *outLen = bal + evenAdd + inputLen;

    if ((size_t)(*outLen + 1) > output_size)
    {
        logErrorEx("L3-App", "Util", "pad0MultipleOf8: output buffer too small (%zu needed, %zu provided)", (size_t)(*outLen + 1), output_size);
        output[0] = '\0';
        return;
    }

    int idx = 0;
    for (int i = 0; i < (bal + evenAdd); i++)
        output[idx++] = '0';

    for (int i = 0; i < inputLen; i++)
        output[idx++] = input[i];

    output[idx] = '\0';
    logDataEx("L3-App", "Util", "Final padded length : %d", *outLen);
    logDataEx("L3-App", "Util", "Final padded data : %s", output);
}

/**
 * To populate the current time
 */
void populateCurrentTime(char timeData[20])
{
    time_t timer;
    struct tm *tm_info;

    timer = time(NULL);
    tm_info = localtime(&timer);

    strftime(timeData, 20, "%Y-%m-%dT%H:%M:%S", tm_info);
}

/**
 * to calculate hmac used by airtel for signature
 */
void calculate_hmac_sha256(const char *key, const char *data, char *hmac_hex)
{
    unsigned char hmac_result[EVP_MAX_MD_SIZE]; // Raw HMAC output
    unsigned int hmac_length = 0;

    HMAC(EVP_sha256(), key, strlen(key), (unsigned char *)data, strlen(data), hmac_result, &hmac_length);

    // Convert binary HMAC to hexadecimal
    for (unsigned int i = 0; i < hmac_length; i++)
    {
        sprintf(&hmac_hex[i * 2], "%02x", hmac_result[i]);
    }

    hmac_hex[hmac_length * 2] = '\0';
}

/**
 * To remove the spaces
 */
void removeSpaces(char *message)
{
    int i = 0, j = 0;

    while (message[i])
    {
        if (message[i] != ' ')
        {
            message[j++] = message[i];
        }
        i++;
    }
    message[j] = '\0';
}

/**
 * To remove the trailing zeros from amount
 */
void trimAmount(char amount[13], char trimmedAmount[13])
{
    long value = strtol(amount, NULL, 10);
    sprintf(trimmedAmount, "%ld", value);
}

/**
 * String to byte array
 */
uint8_t *stringToBytes(const char *input)
{
    if (!input)
        return NULL;

    size_t len = strlen(input);
    uint8_t *bytes = (uint8_t *)malloc(len);
    if (!bytes)
        return NULL;

    for (size_t i = 0; i < len; ++i)
    {
        bytes[i] = (uint8_t)input[i];
    }
    return bytes;
}

/**
 * To write the log mode
 */
int writeLogMode(int mode)
{
    if (mode < 0 || mode > 2)
    {
        return -1;
    }

    const char *filename = "l3_log_mode";

    // Open file for writing (create if not exists, truncate if exists)
    FILE *fp = fopen(filename, "w");
    if (fp == NULL)
    {
        return -2; // failed to open file
    }

    // Write the number
    fprintf(fp, "%d", mode);

    // Flush and close
    fflush(fp);
    fclose(fp);

    return 0; // success
}

/**
 * To get the current log mode or return -1 if file not present
 */
int getLogMode()
{
    const char *filename = "l3_log_mode";
    FILE *fp = fopen(filename, "r");

    if (fp == NULL)
    {
        return -1; // file not present or cannot open
    }

    int mode = -1;
    if (fscanf(fp, "%d", &mode) != 1)
    {
        // Failed to read an integer
        fclose(fp);
        return -1;
    }

    fclose(fp);
    return mode;
}