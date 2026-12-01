using System.Globalization;
using System.Text;
using Pml3OfflineTool.Util;

namespace Pml3OfflineTool.Iso;

/// <summary>One packed / parsed data element, for the ISO trace in the log.</summary>
public sealed record IsoFieldDump(int Field, string LengthPrefix, string DataHex, string Display);

public sealed class PackResult
{
    public IsoResult Code { get; init; }
    public byte[] Message { get; init; } = Array.Empty<byte>();
    public string MessageHex { get; init; } = "";
    /// <summary>Padded value of each field after packing (C keeps these in the request object; used for response validation).</summary>
    public Dictionary<int, string> PackedValues { get; init; } = new();
    public List<IsoFieldDump> Fields { get; init; } = new();
    public string Error { get; init; } = "";
}

public sealed class ParseResult
{
    public IsoResult Code { get; init; }
    public Dictionary<int, string> Values { get; init; } = new();
    public List<IsoFieldDump> Fields { get; init; } = new();
    public string Mti { get; init; } = "";
    public string BitmapHex { get; init; } = "";
    public List<string> Notes { get; init; } = new();
    public string Error { get; init; } = "";
}

/// <summary>
/// Hex-string based ISO8583 packer / parser, a line-by-line port of pml3app ISO8583.c + utils.c.
/// The message is built as a hex string (TPDU + MTI + bitmap + fields) and prefixed with a 2 byte binary length
/// that counts everything after it (TPDU included), exactly like pack() in C.
/// </summary>
public static class IsoPackager
{
    // ------------------------------------------------------------------ packing

    /// <summary>copy_value(): validation done when a value is placed in the request object.</summary>
    public static IsoResult CopyValue(Dictionary<int, string> values, int field, string? value, out string error)
    {
        error = "";
        if (value == null)
        {
            error = $"Value for the Field {field} is NULL";
            return IsoResult.TXN_PACK_VALIDATION_FAILED;
        }
        var def = IsoDefinitions.Fields[field];
        if (value.Length > def.MaxLength)
        {
            error = $"value size is exceeding maxlength of the field for the Field {field} MaxLen: {def.MaxLength} and Length : {value.Length}";
            return IsoResult.TXN_PACK_VALIDATION_FAILED;
        }
        values[field] = value;
        return IsoResult.TXN_SUCCESS;
    }

    public static PackResult Pack(TxnDef txn, string tpdu, Dictionary<int, string> values)
    {
        var msg = new StringBuilder(1024);
        var packed = new Dictionary<int, string>();
        var dumps = new List<IsoFieldDump>();

        // copy_tpdu / copy_mti / copy_bitmap
        msg.Append(tpdu.Length >= IsoDefinitions.TpduLen ? tpdu[..IsoDefinitions.TpduLen] : tpdu);
        msg.Append(txn.ReqMti);
        var bitmapHex = Hex.ToHex(BitmapBytes(txn.Req1To32, txn.Req33To64));
        msg.Append(bitmapHex);

        foreach (var field in IsoDefinitions.FieldsInBitmap(txn.Req1To32, txn.Req33To64))
        {
            var def = IsoDefinitions.Fields[field];
            if (def.Kind != FieldKind.SIMPLE)
                return Fail($"Complex field {field} packing is not supported for {txn.Name}");
            if (!values.TryGetValue(field, out var raw))
                return Fail($"NULL Value Received for packing field {field}");

            if (PadField(def, raw, out var padded) != IsoResult.TXN_SUCCESS)
                return Fail($"Packing Field Data Failed for field {field}");
            if (!FieldLength(def.LenType, padded, out var prefix))
                return Fail($"Packing Field Length Failed for field {field}");

            msg.Append(prefix).Append(padded);
            packed[field] = padded;
            dumps.Add(new IsoFieldDump(field, prefix, padded, Describe(def, padded)));
        }

        var body = msg.ToString();
        int len = body.Length / 2;
        if (len > 0x7FFF) return Fail("Calculating Total Message length failed");

        var full = len.ToString("X4", CultureInfo.InvariantCulture) + body;
        var bytes = Hex.FromHex(full);
        if (bytes == null) return Fail("Failed to Pack the final Message (invalid hex in a field)");

        return new PackResult { Code = IsoResult.TXN_SUCCESS, Message = bytes, MessageHex = Hex.ToHex(bytes), PackedValues = packed, Fields = dumps };

        static PackResult Fail(string e) => new() { Code = IsoResult.TXN_PACK_FAILED, Error = e };
    }

    public static byte[] BitmapBytes(uint first, uint second) => new[]
    {
        (byte)(first >> 24), (byte)(first >> 16), (byte)(first >> 8), (byte)first,
        (byte)(second >> 24), (byte)(second >> 16), (byte)(second >> 8), (byte)second,
    };

    /// <summary>pad_field_data()</summary>
    public static IsoResult PadField(FieldDef def, string value, out string output)
    {
        output = "";
        switch (def.PadType)
        {
            case PadType.PAD_LEFT:
            case PadType.PAD_RIGHT:
                int padLen = def.PadMethod switch
                {
                    PadMethod.PAD_FIXED_LENGTH => def.MaxLength,
                    _ => value.Length % 2 != 0 ? value.Length + 1 : value.Length,
                };
                return PadS(value, def.Syntax, padLen, def.PadChar, def.PadType == PadType.PAD_LEFT, out output);

            case PadType.PAD_NONE:
                if (value.Length % 2 != 0) return IsoResult.TXN_PACK_FAILED;   // "Invalid hex string field Data"
                output = value;                                                // no conversion for PAD_NONE
                return IsoResult.TXN_SUCCESS;

            default: // MIXED_PAD is not implemented in C either
                return IsoResult.TXN_PACK_FAILED;
        }
    }

    /// <summary>padd_left_s / padd_right_s</summary>
    private static IsoResult PadS(string value, Syntax syntax, int padLength, char padChar, bool left, out string output)
    {
        output = "";
        int n = padLength - value.Length;
        if (n < 0) return IsoResult.TXN_FAILED; // "Invalid Pad Length"
        var pad = new string(padChar, n);
        var temp = left ? pad + value : value + pad;
        var converted = ConvertValue(syntax, temp);
        int hexLen = IsoDefinitions.HexStringLen(syntax, padLength);
        output = converted.Length > hexLen ? converted[..hexLen] : converted;
        return IsoResult.TXN_SUCCESS;
    }

    /// <summary>convert_value(): alpha syntaxes become hex of the ASCII bytes, the rest stay as they are.</summary>
    private static string ConvertValue(Syntax syntax, string value) => syntax switch
    {
        Syntax.ALPHA or Syntax.SYMBOL or Syntax.ALPHA_NUMERIC or Syntax.ALPHA_SYMBOL or Syntax.NUMBER_SYMBOL or Syntax.ALPHA_NUMERIC_SYMBOL
            => Hex.AsciiToHex(value),
        _ => value,
    };

    /// <summary>get_field_length() with isDe63 = false (as called from pack_simple_field).</summary>
    public static bool FieldLength(LenType type, string padded, out string prefix)
    {
        prefix = "";
        int len;
        switch (type)
        {
            case LenType.FIXED:
                return true;
            case LenType.LLVAR:
                len = padded.Length / 2;
                if (len > 99) return false;
                prefix = len.ToString("D2", CultureInfo.InvariantCulture);
                return true;
            case LenType.LLVARENC:
                len = padded.Length;
                if (len > 99) return false;
                prefix = len.ToString("D2", CultureInfo.InvariantCulture);
                return true;
            case LenType.TRACK_LEN:
                len = padded.Length;
                if (len > 99) return false;
                prefix = Math.Min(len, 48).ToString("D2", CultureInfo.InvariantCulture);
                return true;
            case LenType.LLLVAR:
                len = padded.Length / 2;
                if (len > 999) return false;
                prefix = len.ToString("D4", CultureInfo.InvariantCulture);
                return true;
            case LenType.LLLLVAR:
                len = padded.Length / 2;
                if (len > 9999) return false;
                prefix = len.ToString("D4", CultureInfo.InvariantCulture);
                return true;
            default:
                return false;
        }
    }

    // ------------------------------------------------------------------ parsing

    /// <summary>
    /// parse(): validates length header and MTI, then walks the fields that are both in the expected response
    /// bitmap and in the received bitmap. STAN (DE11) and TID (DE41) are validated against the request.
    /// </summary>
    public static ParseResult Parse(TxnDef txn, byte[] response, IReadOnlyDictionary<int, string> request)
    {
        var notes = new List<string>();
        var values = new Dictionary<int, string>();
        var dumps = new List<IsoFieldDump>();

        var hex = Hex.ToHex(response);
        if (hex.Length < IsoDefinitions.LengthOfMsgLen)
            return Fail(IsoResult.TXN_PARSE_FAILED, "Invalid Response length Received for parsing");

        int declared = Convert.ToInt32(hex[..4], 16);
        if (declared * 2 != hex.Length - IsoDefinitions.LengthOfMsgLen)
            return Fail(IsoResult.TXN_PARSE_FAILED, $"Corrupted Response Data Received for parsing (length header {declared}, received {(hex.Length - 4) / 2} bytes)");

        if (hex.Length < 34)
            return Fail(IsoResult.TXN_PARSE_FAILED, "Response too short for TPDU + MTI + bitmap");

        var mti = hex.Substring(14, 4);
        if (!string.Equals(mti, txn.RespMti, StringComparison.Ordinal))
            return Fail(IsoResult.TXN_PARSE_VALIDATION_FAILED, $"Invalid MTI received in the response : {mti}");

        var bitmapHex = hex.Substring(18, 16);
        uint rb1 = Convert.ToUInt32(bitmapHex[..8], 16);
        uint rb2 = Convert.ToUInt32(bitmapHex[8..], 16);

        // Fields sent by the host that the C parser does not expect would shift all following fields.
        foreach (var f in IsoDefinitions.FieldsInBitmap(rb1, rb2))
            if (!IsoDefinitions.IsSet(txn.Res1To32, txn.Res33To64, f))
                notes.Add($"Host sent field {f} which is not in the expected response bitmap; following fields may be misaligned (same as pml3app)");

        int pos = 34;
        foreach (var field in IsoDefinitions.FieldsInBitmap(txn.Res1To32, txn.Res33To64))
        {
            if (!IsoDefinitions.IsSet(rb1, rb2, field))
            {
                notes.Add($"Field {field} is not found in the response");
                continue;
            }

            var def = IsoDefinitions.Fields[field];
            if (def.Kind != FieldKind.SIMPLE)
                return Fail(IsoResult.TXN_PARSE_FAILED, "Complex Field parsing Not supported");

            var r = ParseSimpleField(def, hex, ref pos, out var prefix, out var value, out var err);
            if (r != IsoResult.TXN_SUCCESS)
                return Fail(r, $"Failed to parse field {field}: {err}");

            values[field] = value;
            dumps.Add(new IsoFieldDump(field, prefix, value, Describe(def, value)));

            // Field validation (parse_simple_field)
            switch (field)
            {
                case 11:
                    if (!StrNCmpEqual(request.GetValueOrDefault(11, ""), value, value.Length))
                        return Fail(IsoResult.TXN_PACK_VALIDATION_FAILED, $"STAN Validation Failed (sent {request.GetValueOrDefault(11, "")}, received {value})");
                    break;
                case 39:
                    if (!value.StartsWith("3030", StringComparison.Ordinal))
                        notes.Add($"RESPONSE_CODE is not 00 : {Hex.HexToAscii(value)}");
                    break;
                case 41:
                    if (!StrNCmpEqual(request.GetValueOrDefault(41, ""), value, value.Length))
                        return Fail(IsoResult.TXN_PACK_VALIDATION_FAILED, $"TERMINAL_ID Validation Failed (sent {Hex.HexToAscii(request.GetValueOrDefault(41, ""))}, received {Hex.HexToAscii(value)})");
                    break;
            }
        }

        return new ParseResult { Code = IsoResult.TXN_SUCCESS, Values = values, Fields = dumps, Mti = mti, BitmapHex = bitmapHex, Notes = notes };

        ParseResult Fail(IsoResult code, string e) => new() { Code = code, Error = e, Notes = notes, Fields = dumps, Values = values };
    }

    /// <summary>parse_simple_field() length handling.</summary>
    public static IsoResult ParseSimpleField(FieldDef def, string hex, ref int pos, out string prefix, out string value, out string error)
    {
        prefix = ""; value = ""; error = "";
        if (pos >= hex.Length) { error = "no data left"; return IsoResult.TXN_PARSE_FAILED; }

        int length;
        switch (def.LenType)
        {
            case LenType.FIXED:
                length = IsoDefinitions.HexStringLen(def.Syntax, def.MaxLength);
                break;
            case LenType.LLVAR:
            case LenType.LLVARENC:
            case LenType.LLLVAR:
            case LenType.LLLLVAR:
                int digits = def.LenType is LenType.LLVAR or LenType.LLVARENC ? 2 : 4;
                if (pos + digits > hex.Length) { error = "length prefix truncated"; return IsoResult.TXN_PARSE_FAILED; }
                prefix = hex.Substring(pos, digits);
                length = IsoDefinitions.ParserHexStringLen(def.Syntax, LeadingDecimal(prefix));
                pos += digits;
                if (length > IsoDefinitions.ParserHexStringLen(def.Syntax, def.MaxLength))
                {
                    error = "Invalid length for variable length in Response Message";
                    return IsoResult.TXN_PARSE_FAILED;
                }
                break;
            default:
                error = $"invalid length type {def.LenType}";
                return IsoResult.TXN_PARSE_FAILED;
        }

        if (pos + length > hex.Length) { error = $"needs {length} hex chars, only {hex.Length - pos} left"; return IsoResult.TXN_PARSE_FAILED; }
        value = hex.Substring(pos, length);
        pos += length;
        return IsoResult.TXN_SUCCESS;
    }

    /// <summary>strtod() on the BCD length digits: reads leading decimal digits only.</summary>
    private static int LeadingDecimal(string s)
    {
        int v = 0;
        foreach (var c in s)
        {
            if (c < '0' || c > '9') break;
            v = v * 10 + (c - '0');
        }
        return v;
    }

    /// <summary>strncmp(a, b, n) == 0</summary>
    private static bool StrNCmpEqual(string a, string b, int n)
    {
        if (n == 0) return true;
        if (a.Length < n || b.Length < n) return string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
        return string.Compare(a, 0, b, 0, n, StringComparison.OrdinalIgnoreCase) == 0;
    }

    private static string Describe(FieldDef def, string hexValue) => def.Syntax switch
    {
        Syntax.ALPHA or Syntax.SYMBOL or Syntax.ALPHA_NUMERIC or Syntax.ALPHA_SYMBOL or Syntax.NUMBER_SYMBOL or Syntax.ALPHA_NUMERIC_SYMBOL
            => "\"" + Hex.HexToAscii(hexValue) + "\"",
        _ => hexValue,
    };
}
