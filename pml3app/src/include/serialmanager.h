#ifndef SERIALMANAGER_H
#define SERIALMANAGER_H

#include <stdbool.h>
#include <stddef.h>

/**
 * Create and listen the serial usb
 **/
void *createAndListenForUSB();

/**
 * Write to the serial port without blocking indefinitely (thread-safe).
 * Returns bytes written, or -1 if not connected / failed.
 **/
int serialWrite(const char *data, size_t len);

/**
 * To check whether the command is of data socket
 */
bool isDataSocketCommand(const char data[1024 * 2]);

#endif