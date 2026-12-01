namespace Pml3OfflineTool.Iso;

// Direct port of pml3app/src/ISO/ISO8583.h + ISO8583.c definitions.
// Keep this file aligned with field_def[], mti_def[], pro_codes_def[] and bitmap_def[] in the C code.

/// <summary>ISO8583_ERROR_CODES (same numeric values as the C enum).</summary>
public enum IsoResult
{
    TXN_FAILED = -1,
    TXN_SUCCESS = 0,
    TXN_HOST_CONNECTION_FAILED,
    TXN_SEND_TO_HOST_FAILED,
    TXN_RECEIVE_FROM_HOST_FAILED,
    TXN_HOST_CONNECTION_TIMEOUT,
    TXN_RECEIVE_FROM_HOST_TIMEOUT,
    TXN_PACK_VALIDATION_FAILED,
    TXN_PARSE_VALIDATION_FAILED,
    TXN_PACK_FAILED,
    TXN_PARSE_FAILED,
}

public enum Syntax { NUMBER, ALPHA, SYMBOL, ALPHA_NUMERIC, ALPHA_SYMBOL, NUMBER_SYMBOL, ALPHA_NUMERIC_SYMBOL, HEX, TRACK, BLACK_LIST_RECORD, X_NUMERIC, ALPHA_OR_NUMERIC }
public enum LenType { FIXED, LLVAR, LLVARENC, LLLVAR, LLLLVAR, BITMAP, TRACK_LEN }
public enum PadType { PAD_LEFT, PAD_RIGHT, MIXED_PAD, PAD_NONE }
public enum PadMethod { PAD_NIBBLE, PAD_FIXED_LENGTH, PAD_NO_METHOD }
public enum FieldKind { SIMPLE, COMPLEX }

public readonly record struct FieldDef(int Field, FieldKind Kind, LenType LenType, Syntax Syntax, int MaxLength, PadType PadType, char PadChar, PadMethod PadMethod);

public readonly record struct TxnDef(string Name, string ReqMti, string RespMti, string ReqProcCode, uint Req1To32, uint Req33To64, uint Res1To32, uint Res33To64);

public static class IsoDefinitions
{
    public const int TpduLen = 10;        // TPDU_LEN (hex chars)
    public const int LengthOfMsgLen = 4;  // LENGTH_OF_MSG_LEN (hex chars)

    private const FieldKind S = FieldKind.SIMPLE;
    private const FieldKind C = FieldKind.COMPLEX;

    /// <summary>field_def[] — index is the DE number.</summary>
    public static readonly FieldDef[] Fields =
    {
        new(0,  S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(1,  S, LenType.BITMAP,   Syntax.HEX,    16, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(2,  S, LenType.LLVARENC, Syntax.NUMBER, 32, PadType.PAD_RIGHT, 'F', PadMethod.PAD_NIBBLE),
        new(3,  S, LenType.FIXED,    Syntax.NUMBER, 6,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(4,  S, LenType.FIXED,    Syntax.NUMBER, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(5,  S, LenType.FIXED,    Syntax.NUMBER, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(6,  S, LenType.FIXED,    Syntax.NUMBER, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(7,  S, LenType.FIXED,    Syntax.NUMBER, 10, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(8,  S, LenType.FIXED,    Syntax.NUMBER, 8,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(9,  S, LenType.FIXED,    Syntax.NUMBER, 8,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(10, S, LenType.FIXED,    Syntax.NUMBER, 8,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(11, S, LenType.FIXED,    Syntax.NUMBER, 6,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(12, S, LenType.FIXED,    Syntax.NUMBER, 6,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(13, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(14, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(15, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(16, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(17, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(18, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(19, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(20, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(21, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(22, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(23, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(24, S, LenType.FIXED,    Syntax.NUMBER, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(25, S, LenType.FIXED,    Syntax.NUMBER, 2,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(26, S, LenType.FIXED,    Syntax.NUMBER, 2,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(27, S, LenType.FIXED,    Syntax.NUMBER, 2,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(28, S, LenType.FIXED,    Syntax.X_NUMERIC, 8, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(29, S, LenType.FIXED,    Syntax.X_NUMERIC, 8, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(30, S, LenType.FIXED,    Syntax.X_NUMERIC, 8, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(31, S, LenType.FIXED,    Syntax.X_NUMERIC, 8, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(32, S, LenType.LLVAR,    Syntax.NUMBER, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(33, S, LenType.LLVAR,    Syntax.NUMBER, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(34, S, LenType.LLVAR,    Syntax.NUMBER_SYMBOL, 28, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(35, S, LenType.TRACK_LEN, Syntax.TRACK, 48, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(36, S, LenType.LLLVAR,   Syntax.NUMBER, 104, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(37, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC, 12, PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(38, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC, 6,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(39, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC, 2,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(40, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC, 4,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(41, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC_SYMBOL, 8,  PadType.PAD_RIGHT, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(42, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC_SYMBOL, 15, PadType.PAD_RIGHT, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(43, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC_SYMBOL, 40, PadType.PAD_RIGHT, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(44, S, LenType.LLVAR,    Syntax.ALPHA_NUMERIC, 25,  PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(45, S, LenType.LLVAR,    Syntax.ALPHA_NUMERIC, 76,  PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(46, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(47, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(48, C, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(49, S, LenType.FIXED,    Syntax.ALPHA_OR_NUMERIC, 3, PadType.MIXED_PAD, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(50, S, LenType.FIXED,    Syntax.ALPHA_OR_NUMERIC, 3, PadType.MIXED_PAD, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(51, S, LenType.FIXED,    Syntax.ALPHA_OR_NUMERIC, 3, PadType.MIXED_PAD, ' ', PadMethod.PAD_FIXED_LENGTH),
        new(52, S, LenType.FIXED,    Syntax.HEX,    16,  PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(53, S, LenType.FIXED,    Syntax.NUMBER, 44,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(54, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC, 120, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(55, S, LenType.LLLVAR,   Syntax.HEX,    512, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(56, S, LenType.FIXED,    Syntax.ALPHA_NUMERIC_SYMBOL, 6,   PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(57, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(58, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(59, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(60, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 6,   PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(61, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 12,  PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(62, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 6,   PadType.PAD_LEFT, '0', PadMethod.PAD_FIXED_LENGTH),
        new(63, S, LenType.LLLVAR,   Syntax.ALPHA_NUMERIC_SYMBOL, 999, PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
        new(64, S, LenType.FIXED,    Syntax.HEX,    16,  PadType.PAD_NONE, '0', PadMethod.PAD_NO_METHOD),
    };

    /// <summary>SALE_OFFLINE from mti_def / pro_codes_def / bitmap_def ("With Security Pan").</summary>
    public static readonly TxnDef SaleOffline = new(
        Name: "SALE_OFFLINE",
        ReqMti: "0220", RespMti: "0230", ReqProcCode: "000000",
        Req1To32: 0x70380580, Req33To64: 0x0CC00B06,
        Res1To32: 0x70380480, Res33To64: 0x0E800000);

    /// <summary>DE numbers whose bit is set, in ascending order (same walk as the C loops).</summary>
    public static IEnumerable<int> FieldsInBitmap(uint first, uint second)
    {
        for (int i = 0; i < 2; i++)
        {
            uint bm = i == 0 ? first : second;
            int start = i == 0 ? 1 : 33;
            for (int j = 0; j < 32; j++)
                if ((bm & (0x80000000u >> j)) != 0) yield return start + j;
        }
    }

    public static bool IsSet(uint first, uint second, int field) =>
        field <= 32 ? (first & (0x80000000u >> (field - 1))) != 0 : (second & (0x80000000u >> (field - 33))) != 0;

    /// <summary>utils.c get_hex_string_len.</summary>
    public static int HexStringLen(Syntax syntax, int maxLength) => syntax switch
    {
        Syntax.NUMBER or Syntax.HEX or Syntax.TRACK => maxLength % 2 != 0 ? maxLength + 1 : maxLength,
        Syntax.ALPHA or Syntax.SYMBOL or Syntax.ALPHA_NUMERIC or Syntax.ALPHA_SYMBOL or Syntax.NUMBER_SYMBOL or Syntax.ALPHA_NUMERIC_SYMBOL => maxLength * 2,
        _ => 0,
    };

    /// <summary>utils.c get_parser_hex_string_len.</summary>
    public static int ParserHexStringLen(Syntax syntax, int len) => syntax switch
    {
        Syntax.NUMBER => len,
        Syntax.ALPHA or Syntax.HEX or Syntax.SYMBOL or Syntax.ALPHA_NUMERIC or Syntax.ALPHA_SYMBOL or Syntax.NUMBER_SYMBOL or Syntax.ALPHA_NUMERIC_SYMBOL => len * 2,
        _ => 0,
    };

    public static string ErrorString(IsoResult code) => code switch
    {
        // hostmanager.c getHostErrorString — strings are stored in HostError, keep them identical
        IsoResult.TXN_HOST_CONNECTION_FAILED => "Host connection failed",
        IsoResult.TXN_SEND_TO_HOST_FAILED => "Sending data to host failed",
        IsoResult.TXN_RECEIVE_FROM_HOST_FAILED => "Received from host failed",
        IsoResult.TXN_HOST_CONNECTION_TIMEOUT => "Host connection timeout",
        IsoResult.TXN_RECEIVE_FROM_HOST_TIMEOUT => "Receive from host timeout",
        IsoResult.TXN_PACK_VALIDATION_FAILED or IsoResult.TXN_PACK_FAILED => "Data pack validation failed",
        IsoResult.TXN_PARSE_VALIDATION_FAILED or IsoResult.TXN_PARSE_FAILED => "Parse validation failed",
        _ => "Error in processing with the host.",
    };
}
