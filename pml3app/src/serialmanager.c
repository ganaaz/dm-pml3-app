#include <stdio.h>
#include <string.h>
#include <fcntl.h>   // Contains file controls like O_RDWR
#include <errno.h>   // Error integer and strerror() function
#include <termios.h> // Contains POSIX terminal control definitions
#include <unistd.h>  // write(), read(), close()
#include <stdlib.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <sys/socket.h>

#include "include/commonutil.h"
#include "include/serialmanager.h"
#include "include/config.h"
#include "include/logutil.h"
#include "include/commandmanager.h"
#include "include/appcodes.h"
#include <sys/select.h>
#include <pthread.h>

#define COMMAND_DOWNLOAD_FILE_WITH_QUOTE "\"download_file\""

#define SERIAL_DEVICE "/dev/ttyGS0"
#define SERIAL_REOPEN_DELAY_SEC 2       // Wait between attempts to (re)open the port
#define SERIAL_WRITE_TIMEOUT_MS 3000    // Max time a single write may wait for the host to drain
#define SERIAL_OPEN_FAIL_LOG_EVERY 30   // Log open failures only every N attempts (~1 min)

int SERIAL_PORT = -1;
int IS_SERIAL_CONNECTED;
extern volatile __sig_atomic_t shutdown_requested;

// Guards SERIAL_PORT open/close and every write, so the listener thread and the
// transaction/status threads never write to a port that is being closed or reopened.
static pthread_mutex_t serialMutex = PTHREAD_MUTEX_INITIALIZER;

// Set by a writer when the port reports a hard error (e.g. EIO after the USB host went away),
// so the listener thread reopens the port.
static volatile int serialReopenRequested = 0;

/**
 * Open and configure the USB gadget serial port. Returns the fd or -1.
 * The port is non-blocking so a host that is not reading can never hang a write.
 */
static int openSerialPort(bool logFailure)
{
    int fd = open(SERIAL_DEVICE, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0)
    {
        if (logFailure)
        {
            logErrorEx("L3-App", "Serial", "Failed to open serial port: %s", strerror(errno));
        }
        return -1;
    }

    struct termios tty;
    if (tcgetattr(fd, &tty) != 0)
    {
        logErrorEx("L3-App", "Serial", "Error %i from tcgetattr: %s", errno, strerror(errno));
        close(fd);
        return -1;
    }

    tty.c_cflag &= ~PARENB;
    tty.c_cflag &= ~CSTOPB;
    tty.c_cflag &= ~CSIZE;
    tty.c_cflag |= CS8;
    tty.c_cflag &= ~CRTSCTS;
    tty.c_cflag |= CREAD | CLOCAL;

    tty.c_lflag &= ~ICANON;
    tty.c_lflag &= ~ECHO;
    tty.c_lflag &= ~ECHOE;
    tty.c_lflag &= ~ECHONL;
    tty.c_lflag &= ~ISIG;
    tty.c_iflag &= ~(IXON | IXOFF | IXANY);
    tty.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL);

    tty.c_oflag &= ~OPOST;
    tty.c_oflag &= ~ONLCR;

    tty.c_cc[VTIME] = 0; // No blocking wait — we use select() instead
    tty.c_cc[VMIN] = 0;

    cfsetispeed(&tty, B57600);
    cfsetospeed(&tty, B57600);

    if (tcsetattr(fd, TCSANOW, &tty) != 0)
    {
        logErrorEx("L3-App", "Serial", "Error %i from tcsetattr: %s", errno, strerror(errno));
        close(fd);
        return -1;
    }

    // Drop anything left over from a previous connection
    tcflush(fd, TCIOFLUSH);
    return fd;
}

/**
 * Close the serial port and mark it disconnected. Safe to call from the listener thread only.
 */
static void closeSerialPort(const char *reason)
{
    pthread_mutex_lock(&serialMutex);
    if (SERIAL_PORT >= 0)
    {
        logErrorEx("L3-App", "Serial", "Closing serial port: %s", reason);
        close(SERIAL_PORT);
    }
    SERIAL_PORT = -1;
    IS_SERIAL_CONNECTED = 0;
    serialReopenRequested = 0;
    pthread_mutex_unlock(&serialMutex);
}

/**
 * Sleep up to the given seconds, returning early when shutdown is requested.
 */
static void serialSleep(int seconds)
{
    for (int i = 0; i < seconds * 10 && !shutdown_requested; i++)
    {
        usleep(100 * 1000);
    }
}

/**
 * Write to the serial port without ever blocking indefinitely.
 * Returns the number of bytes written, or -1 if the port is not connected / the write failed.
 */
int serialWrite(const char *data, size_t len)
{
    if (data == NULL || len == 0)
    {
        return 0;
    }

    pthread_mutex_lock(&serialMutex);

    if (SERIAL_PORT < 0 || IS_SERIAL_CONNECTED != 1)
    {
        pthread_mutex_unlock(&serialMutex);
        logDataEx("L3-App", "Serial", "Serial port not connected, not writing anything");
        return -1;
    }

    size_t written = 0;
    int waitedMs = 0;
    while (written < len)
    {
        ssize_t n = write(SERIAL_PORT, data + written, len - written);
        if (n > 0)
        {
            written += (size_t)n;
            continue;
        }

        if (n < 0 && errno == EINTR)
        {
            continue;
        }

        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            // Host is not draining the port. Wait a little, but never forever.
            if (waitedMs >= SERIAL_WRITE_TIMEOUT_MS)
            {
                logErrorEx("L3-App", "Serial", "Serial write timed out after %d ms (%u/%u bytes sent), host not reading",
                           waitedMs, (unsigned)written, (unsigned)len);
                break;
            }
            fd_set writefds;
            FD_ZERO(&writefds);
            FD_SET(SERIAL_PORT, &writefds);
            struct timeval tv = {0, 100 * 1000};
            select(SERIAL_PORT + 1, NULL, &writefds, NULL, &tv);
            waitedMs += 100;
            continue;
        }

        // Hard error (EIO after USB disconnect, etc.) — ask the listener to reopen
        logErrorEx("L3-App", "Serial", "Serial write failed: %s, requesting reconnect", strerror(errno));
        IS_SERIAL_CONNECTED = 0;
        serialReopenRequested = 1;
        break;
    }

    pthread_mutex_unlock(&serialMutex);
    return written == len ? (int)written : -1;
}

void *createAndListenForUSB()
{
    logInfoEx("Serial", "", "Going to create serial listener");

    char readBuffer[1024 * 5];
    int openFailures = 0;

    // Outer loop: (re)open the port. A USB host disconnect/restart hangs up the gadget tty,
    // and the old fd never works again, so we must close and reopen it.
    while (!shutdown_requested)
    {
        int fd = openSerialPort(openFailures % SERIAL_OPEN_FAIL_LOG_EVERY == 0);
        if (fd < 0)
        {
            openFailures++;
            serialSleep(SERIAL_REOPEN_DELAY_SEC);
            continue;
        }
        openFailures = 0;

        pthread_mutex_lock(&serialMutex);
        SERIAL_PORT = fd;
        serialReopenRequested = 0;
        pthread_mutex_unlock(&serialMutex);

        logInfoEx("Serial", "", "Serial port opened, listening for commands");

        // Inner loop: read commands until the port goes bad
        while (!shutdown_requested)
        {
            if (serialReopenRequested)
            {
                closeSerialPort("write error reported");
                break;
            }

            // Wait up to 1 second for data to be available on the serial port
            fd_set readfds;
            FD_ZERO(&readfds);
            FD_SET(fd, &readfds);
            struct timeval timeout = {1, 0}; // 1 second

            int activity = select(fd + 1, &readfds, NULL, NULL, &timeout);
            if (activity < 0)
            {
                if (errno == EINTR)
                    continue;
                logErrorEx("L3-App", "Serial", "select() error on serial port: %s", strerror(errno));
                closeSerialPort("select error");
                break;
            }
            if (activity == 0)
                continue; // Timeout — loop back and check shutdown_requested

            // Data is available — read it
            memset(readBuffer, '\0', sizeof(readBuffer));
            int readCount = 0;
            bool hungUp = false;
            bool firstRead = true;

            do
            {
                char buffer[256] = {0};
                int bytesRead = read(fd, buffer, sizeof(buffer));
                if (bytesRead > 0)
                {
                    firstRead = false;
                    logDataEx("L3-App", "Serial", "Serial read chunk length: %d", bytesRead);
                    logDataEx("L3-App", "Serial", "Data is: %.*s", bytesRead, buffer);

                    // Guard against overflow
                    if (readCount + bytesRead >= (int)sizeof(readBuffer) - 1)
                    {
                        logErrorEx("L3-App", "Serial", "Serial read buffer overflow, discarding message");
                        readCount = 0;
                        break;
                    }

                    memcpy(readBuffer + readCount, buffer, bytesRead);
                    readCount += bytesRead;
                }
                else if (bytesRead == 0)
                {
                    // select() said readable but nothing came: the tty was hung up
                    // (USB host disconnected / restarted).
                    if (firstRead)
                        hungUp = true;
                    break;
                }
                else
                {
                    if (errno == EINTR)
                        continue;
                    if (errno != EAGAIN && errno != EWOULDBLOCK)
                    {
                        logErrorEx("L3-App", "Serial", "Serial read error: %s", strerror(errno));
                        hungUp = true;
                    }
                    break;
                }
            } while (1);

            if (hungUp)
            {
                closeSerialPort("USB host disconnected");
                break;
            }

            if (readCount == 0)
                continue;

            readBuffer[readCount] = '\0';
            logDataEx("L3-App", "Serial", "Total data read count: %d", readCount);
            logDataEx("L3-App", "Serial", "Complete data: %s", readBuffer);

            IS_SERIAL_CONNECTED = 1;

            // +1 for null terminator
            char *data = (char *)malloc(readCount + 1);
            if (data == NULL)
            {
                logErrorEx("L3-App", "Serial", "malloc failed for serial data");
                continue;
            }
            memcpy(data, readBuffer, readCount);
            data[readCount] = '\0';

            logDataEx("L3-App", "Serial", "Serial received message: %s", data);

            char *response = NULL;
            if (isDataSocketCommand(data))
            {
                logDataEx("L3-App", "Serial", "Data socket command message received");
                response = handleClientFetchMessage(data);
            }
            else
            {
                logDataEx("L3-App", "Serial", "Normal transaction data message received");
                response = handleClientMessage(data);
            }
            free(data);

            if (response == NULL)
            {
                logDataEx("L3-App", "Serial", "Null response, nothing to send");
            }
            else if (strlen(response) == 0)
            {
                logDataEx("L3-App", "Serial", "Empty response, nothing to send");
            }
            else
            {
                logDataEx("L3-App", "Serial", "Length of response: %d", strlen(response));
                serialWrite(response, strlen(response));
                free(response);
            }
        }

        if (!shutdown_requested)
        {
            // Give the USB host time to come back before reopening
            serialSleep(SERIAL_REOPEN_DELAY_SEC);
        }
    }

    closeSerialPort("shutdown requested");
    logErrorEx("L3-App", "Serial", "Shutdown requested, exiting USB serial listener");
    return NULL;
}

/**
 * To check whether the command is of data socket
 */
bool isDataSocketCommand(const char data[1024 * 2])
{
    if (strstr(data, COMMAND_FETCH_AUTH) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_FETCH_ACK) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_GET_DEVICE_ID) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_GET_PENDING_OFFLINE) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_DO_BEEP) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_SET_TIME) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_IS_KEY_PRESENT) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_DESTROY_KEY) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_DOWNLOAD_FILE_WITH_QUOTE) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_GET_FIRMWARE_VERSION) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_GET_PRODUCT_ORDER_NUMBER) != NULL)
    {
        return true;
    }

    if (strstr(data, COMMAND_GET_KSN) != NULL)
    {
        return true;
    }

    return false;
}
