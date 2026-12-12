# PML3 Offline Transaction Tool

A Windows command-line tool that does what pml3app's `handleHostOfflineTransactions` thread does. It runs on its own machine, not on the device: it works on a copy of the device DB (`trxdata-pml3.db`), using a local copy of the device's `app_config.json`:

1. reads pending offline sales from `trxdata-pml3.db`
2. builds the ISO8583 0220 message, with the same bitmap and fields as pml3app
3. connects to the host, sends the message and reads the 0230
4. writes the result back to the DB, updating the same columns pml3app updates

It also shows counts (success / pending / failed) and exports transactions as JSON.

The tool prints the same version and release date as pml3app. Both are read when the tool is built: the version from `../pml3app/version` and the date from `RELEASE_DATE` in `../pml3app/src/config.c`.

## Files on the target machine

```
Pml3OfflineTool.exe          single self-contained exe, no .NET install needed
config\app_config.json       required: local copy of the device's config/app_config.json (unchanged)
config\tool_config.json      optional: tool-only settings (built-in defaults are used if missing)
```

The tool creates `logs\`, `backups\` and `exports\` next to the exe.

`config/app_config.json` in this folder is a copy of `pml3app/src/config/app_config.json`, and the build puts it in the publish folder. It is not kept in sync automatically: before using the tool in prod, replace it with the `app_config.json` of the device whose DB you are processing (the TID, MID, NII, TPDU, station ID and host must match that device).

## Build

Requires the .NET 10 SDK on the build machine only.

```
publish-win.bat        (Windows)
./publish-win.sh       (macOS / Linux)
```

The output is `publish/win-x64/Pml3OfflineTool.exe` (about 39 MB). The build must run inside this repo so that it can read the pml3app version.

## Use

Double-click the exe, or run it with no arguments. It loads `config\app_config.json` (if it is not there, it asks for its path and exits when none is given), asks for the path of the DB copied from the device, shows a summary, then shows this menu:

```
1) Summary - success / pending / failed counts
2) Export transactions as JSON
3) Send pending offline transactions to host      (asks how many, then asks to confirm)
4) Open another DB
```

Command line, for scripts:

```
Pml3OfflineTool summary --db trxdata-pml3.db
Pml3OfflineTool export  --db trxdata-pml3.db --filter pending --out pending.json
Pml3OfflineTool export  --db trxdata-pml3.db --id <TransactionId> --stdout
Pml3OfflineTool send    --db trxdata-pml3.db --count 50 [--yes]
Pml3OfflineTool send    --db trxdata-pml3.db --count all --yes
```

Export filters:

| Filter | Rows |
|---|---|
| `pending` | rows the tool would send |
| `host-success` | HostStatus = Success |
| `host-failure` | HostStatus = Failure |
| `host-pending-all` | HostStatus = Pending, any type |
| `txn-failure` | TxnStatus = Failure |
| `reversal-pending` | ReversalStatus = Pending |
| `all` | every row |

Exit codes: `0` ok, `1` error, `2` bad input or config, `3` send finished with host errors.

## What is sent and what is updated (same as pml3app)

- **Rows selected:** `HostStatus = 'Pending' and ProcessingCode = '000000' and TxnStatus = 'Success'`, oldest first by RowId. The row is read again just before it is sent and skipped if it changed.
- **Message:** MTI 0220, bitmap `703805800CC00B06`, fields 2, 3, 4, 11, 12, 13, 22, 24, 25, 37, 38, 41, 42, 53, 55, 56, 62 and 63. They are built from the same columns and config values as `processHostOfflineTxn()`, including the DE63 narration.
- **Response checks:** the MTI must be 0230, and the STAN and TID must match the request.
- **Response code 00:** HostStatus is set to `Success`, HostError is cleared, and RRN, AuthCode and HostResultCode are stored.
- **Any other response code:** the row stays `Pending`. RRN, AuthCode and HostResultCode are stored and HostErrorCategory is cleared.
- **Connection, timeout or parse error:** the row stays `Pending`, HostRetry goes up by 1, and HostError gets the same text pml3app writes. On a timeout, HostErrorCategory is set to `Timeout`.
- **Raw host response:** whenever bytes come back from the host (even if the response is then rejected), they are stored as lowercase hex in `HostRawResponse`, like pml3app does. If nothing was received, the existing value is kept. A DB from an older pml3app that has no `HostRawResponse` column gets a warning at open, and the raw response is not stored.
- **DB structure:** never changed. The only write is the `UPDATE` from pml3app's `updateHostResponse()`, plus `HostRawResponse` when the DB has that column.

Differences from pml3app, all on the safe side:

- **Backup:** optional DB backup before the first send of a session (`backupBeforeSend`, off by default).
- **Stop guard:** a run stops after 5 consecutive connection errors or timeouts (`stopAfterConsecutiveHostErrors`, 0 = never stop).
- **Reading the response:** the response is read using its 2-byte length header, not a single `recv()`, so a reply split across TCP packets is still read completely.
- **Ctrl+C:** stops the run after the current transaction. A transaction that has been sent always has its result saved.

The tool updates the DB copy it was given, not the DB on the device. Transactions it sends successfully are still `Pending` in the device's own DB, so pml3app will send them again when it next reaches the host, unless the device DB is replaced or those transactions are cleared there.

## Configuration (`config/tool_config.json`)

| Setting | Default | Meaning |
|---|---|---|
| `appConfigPath` | `config/app_config.json` | local copy of the device's app_config.json (required); relative paths in this file are resolved from the exe folder |
| `defaultDbPath` | empty | offered as the default answer to the DB prompt |
| `host.ipOverride` / `portOverride` / `txnTimeoutSecondsOverride` | null | use a different host than app_config; null = use `hostIP` / `hostPort` / `hostTxnTimeout` from app_config |
| `processing.batchSize` | 10 | DB page size, as in pml3app |
| `processing.delayBetweenTxnMs` | 0 | pause between transactions, in milliseconds |
| `processing.stopAfterConsecutiveHostErrors` | 5 | stop the run after this many connection errors / timeouts in a row; 0 = never stop |
| `processing.backupBeforeSend` / `backupDirectory` | false / `backups` | when true, back up the DB before the first send of a session |
| `export.directory` | `exports` | default folder for JSON exports |
| `logging.directory` | `logs` | log folder |
| `logging.minimumLevel` | Information | Verbose, Debug, Information, Warning or Error; Debug adds the ISO hex and each field |
| `logging.rollingInterval` | Day | start a new file every Hour, Day or Month (Infinite = only on size) |
| `logging.fileSizeLimitMB` | 10 | also start a new file at this size |
| `logging.retainedFileCount` | 30 | older files are deleted |
| `logging.logIsoMessages` | true | write the ISO request / response trace (at Debug level) |

From app_config.json the tool uses `terminalId`, `merchantId`, `nii`, `tpdu`, `hostIP`, `hostPort`, `hostTxnTimeout`, `stationId` and `useISOHost`. When `useISOHost` is false the tool does not send, the same as pml3app.

## Testing without the host

```
Pml3OfflineTool mock-host --port 5804 [--rc 00|05|...] [--delay-ms 0] [--no-reply]
```

`mock-host` starts a local 0220 → 0230 host. Point `host.ipOverride` / `portOverride` at it, or use a copy of app_config.json that points at it.

## Code map

| Path | Contents |
|---|---|
| `src/Iso/IsoDefinitions.cs` | `field_def`, MTI, processing code and bitmap tables from `ISO/ISO8583.c` |
| `src/Iso/IsoPackager.cs` | port of `pack()` / `parse()` and the padding and length rules from `ISO8583.c` and `utils.c` |
| `src/Iso/OfflineSaleMessage.cs` | port of the request build in `processHostOfflineTxn()`, `generateNarrationData()` and `sale_offline.c` |
| `src/Host/HostClient.cs` | port of `comms.c` |
| `src/Processing/OfflineProcessor.cs` | `processHostPendingTransactions()` loop and response handling |
| `src/Data/TransactionRepository.cs` | the SQL, matching `dboperations.c` |

If the ISO field table, the bitmap or the narration changes in pml3app, change the same thing here.
