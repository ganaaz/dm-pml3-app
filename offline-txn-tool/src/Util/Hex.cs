using System.Text;

namespace Pml3OfflineTool.Util;

public static class Hex
{
    /// <summary>Lower-case hex, same as pml3app bytearray_to_hexstr ("%02hhx").</summary>
    public static string ToHex(ReadOnlySpan<byte> bytes) => Convert.ToHexString(bytes).ToLowerInvariant();

    /// <summary>pml3app hexstr_to_bytearray: fails (null) on odd length or non-hex characters.</summary>
    public static byte[]? FromHex(string hex)
    {
        if (hex.Length % 2 != 0 || !IsHex(hex)) return null;
        return Convert.FromHexString(hex);
    }

    public static bool IsHex(string s) => s.All(Uri.IsHexDigit);

    /// <summary>ASCII text to lower-case hex (pml3app convert_value for alpha syntaxes).</summary>
    public static string AsciiToHex(string s) => ToHex(Encoding.Latin1.GetBytes(s));

    /// <summary>ASCII text to upper-case hex (pml3app string2hexString, "%02X").</summary>
    public static string AsciiToHexUpper(string s) => Convert.ToHexString(Encoding.Latin1.GetBytes(s));

    /// <summary>Hex to ASCII text; empty string when the hex is invalid.</summary>
    public static string HexToAscii(string hex)
    {
        var b = FromHex(hex);
        return b == null ? "" : Encoding.Latin1.GetString(b);
    }
}
