using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Net.Http;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Windows.Storage;
using Windows.Storage.Streams;

namespace Screenbox.Core.Playback;

internal readonly record struct SubtitleCue(TimeSpan Start, TimeSpan End, string Text, TimeSpan MaxEndSoFar);

internal static class ExternalSubtitleParser
{
    private const int MaxSubtitleBytes = 10 * 1024 * 1024;
    private static readonly HttpClient HttpClient = CreateHttpClient();

    private static HttpClient CreateHttpClient()
    {
        HttpClient client = new()
        {
            Timeout = TimeSpan.FromSeconds(20),
            MaxResponseContentBufferSize = MaxSubtitleBytes
        };
        client.DefaultRequestHeaders.TryAddWithoutValidation("User-Agent", "Screenbox-MF/1.0");
        return client;
    }

    public static async Task<string> LoadFromUriAsync(Uri uri, CancellationToken cancellationToken = default)
    {
        if (uri is null)
        {
            throw new ArgumentNullException(nameof(uri));
        }

        if (!string.Equals(uri.Scheme, Uri.UriSchemeHttp, StringComparison.OrdinalIgnoreCase) &&
            !string.Equals(uri.Scheme, Uri.UriSchemeHttps, StringComparison.OrdinalIgnoreCase))
        {
            throw new ArgumentException("Only HTTP and HTTPS subtitle URLs are supported.", nameof(uri));
        }

        using HttpResponseMessage response = await HttpClient
            .GetAsync(uri, HttpCompletionOption.ResponseHeadersRead, cancellationToken)
            .ConfigureAwait(false);
        response.EnsureSuccessStatusCode();

        if (response.Content.Headers.ContentLength is > MaxSubtitleBytes)
        {
            throw new InvalidDataException("Subtitle file exceeds the 10 MB size limit.");
        }

        await using Stream stream = await response.Content
            .ReadAsStreamAsync(cancellationToken)
            .ConfigureAwait(false);
        using MemoryStream memory = new();
        byte[] buffer = new byte[16384];
        int totalBytes = 0;

        while (true)
        {
            int read = await stream.ReadAsync(buffer, 0, buffer.Length, cancellationToken).ConfigureAwait(false);
            if (read <= 0)
            {
                break;
            }

            totalBytes += read;
            if (totalBytes > MaxSubtitleBytes)
            {
                throw new InvalidDataException("Subtitle file exceeds the 10 MB size limit.");
            }

            memory.Write(buffer, 0, read);
        }

        return DecodeUtf8(memory.ToArray());
    }

    public static async Task<string> LoadFromFileAsync(StorageFile file, CancellationToken cancellationToken = default)
    {
        if (file is null)
        {
            throw new ArgumentNullException(nameof(file));
        }

        IBuffer buffer = await FileIO.ReadBufferAsync(file).AsTask(cancellationToken).ConfigureAwait(false);
        if (buffer.Length > MaxSubtitleBytes)
        {
            throw new InvalidDataException("Subtitle file exceeds the 10 MB size limit.");
        }

        byte[] bytes = new byte[buffer.Length];
        using DataReader reader = DataReader.FromBuffer(buffer);
        reader.ReadBytes(bytes);
        return DecodeUtf8(bytes);
    }

    public static IReadOnlyList<SubtitleCue> Parse(string content)
    {
        if (string.IsNullOrWhiteSpace(content))
        {
            return Array.Empty<SubtitleCue>();
        }

        string normalized = content.TrimStart('\uFEFF')
            .Replace("\r\n", "\n", StringComparison.Ordinal)
            .Replace('\r', '\n');

        string[] lines = normalized.Split('\n');
        List<SubtitleCue> cues = new();
        int i = 0;

        while (i < lines.Length)
        {
            while (i < lines.Length && string.IsNullOrWhiteSpace(lines[i]))
            {
                i++;
            }

            if (i >= lines.Length)
            {
                break;
            }

            int blockStart = i;
            while (i < lines.Length && !string.IsNullOrWhiteSpace(lines[i]))
            {
                i++;
            }

            int blockEnd = i;
            TryParseBlock(lines, blockStart, blockEnd, cues);
        }

        if (cues.Count == 0)
        {
            return Array.Empty<SubtitleCue>();
        }

        cues.Sort(static (a, b) =>
        {
            int cmp = a.Start.CompareTo(b.Start);
            return cmp != 0 ? cmp : a.End.CompareTo(b.End);
        });

        TimeSpan maxEnd = TimeSpan.Zero;
        SubtitleCue[] result = new SubtitleCue[cues.Count];
        for (int idx = 0; idx < cues.Count; idx++)
        {
            SubtitleCue cue = cues[idx];
            if (cue.End > maxEnd)
            {
                maxEnd = cue.End;
            }

            result[idx] = cue with { MaxEndSoFar = maxEnd };
        }

        return result;
    }

    public static string FindActiveCueText(IReadOnlyList<SubtitleCue> cues, TimeSpan position)
    {
        if (cues.Count == 0 || position < TimeSpan.Zero)
        {
            return string.Empty;
        }

        int low = 0;
        int high = cues.Count - 1;
        int right = -1;

        while (low <= high)
        {
            int mid = low + ((high - low) >> 1);
            if (cues[mid].Start <= position)
            {
                right = mid;
                low = mid + 1;
            }
            else
            {
                high = mid - 1;
            }
        }

        if (right < 0)
        {
            return string.Empty;
        }

        string? singleMatch = null;
        List<string>? multiMatches = null;

        for (int i = right; i >= 0; i--)
        {
            SubtitleCue cue = cues[i];
            if (cue.MaxEndSoFar <= position)
            {
                break;
            }

            if (cue.End > position)
            {
                if (singleMatch is null)
                {
                    singleMatch = cue.Text;
                }
                else
                {
                    if (multiMatches is null)
                    {
                        multiMatches = new List<string> { singleMatch };
                    }

                    multiMatches.Add(cue.Text);
                }
            }
        }

        if (multiMatches is not null)
        {
            multiMatches.Reverse();
            return string.Join("\n", multiMatches);
        }

        return singleMatch ?? string.Empty;
    }

    private static string DecodeUtf8(byte[] bytes)
    {
        if (bytes.Length == 0)
        {
            return string.Empty;
        }

        int offset = bytes.Length >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF ? 3 : 0;
        return Encoding.UTF8.GetString(bytes, offset, bytes.Length - offset);
    }

    private static void TryParseBlock(string[] lines, int start, int end, List<SubtitleCue> output)
    {
        string firstLine = lines[start].Trim();
        if (IsWebVttMetadataHeader(firstLine))
        {
            return;
        }

        int timingLineIndex = -1;
        for (int i = start; i < end; i++)
        {
            if (lines[i].Contains("-->", StringComparison.Ordinal))
            {
                timingLineIndex = i;
                break;
            }
        }

        if (timingLineIndex < 0)
        {
            return;
        }

        if (!TryParseTimingLine(lines[timingLineIndex], out TimeSpan cueStart, out TimeSpan cueEnd) ||
            cueEnd <= cueStart)
        {
            return;
        }

        if (timingLineIndex + 1 >= end)
        {
            return;
        }

        StringBuilder sb = new();
        for (int i = timingLineIndex + 1; i < end; i++)
        {
            string cleaned = CleanCueLine(lines[i]);
            if (cleaned.Length == 0)
            {
                continue;
            }

            if (sb.Length > 0)
            {
                sb.Append('\n');
            }

            sb.Append(cleaned);
        }

        if (sb.Length > 0)
        {
            output.Add(new SubtitleCue(cueStart, cueEnd, sb.ToString(), cueEnd));
        }
    }

    private static bool IsWebVttMetadataHeader(string line)
    {
        return MatchesHeaderPrefix(line, "WEBVTT") ||
               MatchesHeaderPrefix(line, "NOTE") ||
               MatchesHeaderPrefix(line, "STYLE") ||
               MatchesHeaderPrefix(line, "REGION");
    }

    private static bool MatchesHeaderPrefix(string line, string prefix)
    {
        if (!line.StartsWith(prefix, StringComparison.Ordinal))
        {
            return false;
        }

        return line.Length == prefix.Length || line[prefix.Length] is ' ' or '\t';
    }

    private static bool TryParseTimingLine(string line, out TimeSpan start, out TimeSpan end)
    {
        start = default;
        end = default;

        int arrowIndex = line.IndexOf("-->", StringComparison.Ordinal);
        if (arrowIndex <= 0)
        {
            return false;
        }

        ReadOnlySpan<char> left = line.AsSpan(0, arrowIndex).Trim();
        ReadOnlySpan<char> right = line.AsSpan(arrowIndex + 3).Trim();

        int settingsSeparator = right.IndexOfAny(' ', '\t');
        if (settingsSeparator >= 0)
        {
            right = right.Slice(0, settingsSeparator);
        }

        return TryParseTimestamp(left, out start) && TryParseTimestamp(right, out end);
    }

    private static bool TryParseTimestamp(ReadOnlySpan<char> token, out TimeSpan result)
    {
        result = default;
        if (token.IsEmpty)
        {
            return false;
        }

        int firstColon = token.IndexOf(':');
        if (firstColon <= 0)
        {
            return false;
        }

        ReadOnlySpan<char> rest = token.Slice(firstColon + 1);
        int secondColon = rest.IndexOf(':');

        int hours = 0;
        ReadOnlySpan<char> minutesSpan;
        ReadOnlySpan<char> secondsAndFracSpan;

        if (secondColon >= 0)
        {
            if (!int.TryParse(token.Slice(0, firstColon), NumberStyles.None, CultureInfo.InvariantCulture, out hours))
            {
                return false;
            }

            minutesSpan = rest.Slice(0, secondColon);
            secondsAndFracSpan = rest.Slice(secondColon + 1);
        }
        else
        {
            minutesSpan = token.Slice(0, firstColon);
            secondsAndFracSpan = rest;
        }

        if (!int.TryParse(minutesSpan, NumberStyles.None, CultureInfo.InvariantCulture, out int minutes) ||
            minutes is < 0 or > 59)
        {
            return false;
        }

        int fracSeparator = secondsAndFracSpan.IndexOfAny(',', '.');
        ReadOnlySpan<char> secondsSpan = fracSeparator >= 0
            ? secondsAndFracSpan.Slice(0, fracSeparator)
            : secondsAndFracSpan;

        if (!int.TryParse(secondsSpan, NumberStyles.None, CultureInfo.InvariantCulture, out int seconds) ||
            seconds is < 0 or > 59)
        {
            return false;
        }

        long extraTicks = 0;
        if (fracSeparator >= 0)
        {
            ReadOnlySpan<char> fracSpan = secondsAndFracSpan.Slice(fracSeparator + 1);
            if (fracSpan.IsEmpty)
            {
                return false;
            }

            long scale = TimeSpan.TicksPerSecond / 10;
            for (int i = 0; i < fracSpan.Length; i++)
            {
                char ch = fracSpan[i];
                if (ch is < '0' or > '9')
                {
                    return false;
                }

                if (scale > 0)
                {
                    extraTicks += (ch - '0') * scale;
                    scale /= 10;
                }
            }
        }

        result = new TimeSpan(0, hours, minutes, seconds) + TimeSpan.FromTicks(extraTicks);
        return true;
    }

    private static string CleanCueLine(string line)
    {
        if (string.IsNullOrEmpty(line))
        {
            return string.Empty;
        }

        StringBuilder sb = new(line.Length);
        int i = 0;

        while (i < line.Length)
        {
            char ch = line[i];

            if (ch == '<')
            {
                int close = line.IndexOf('>', i + 1);
                if (close > i)
                {
                    i = close + 1;
                    continue;
                }
            }
            else if (ch == '{' && i + 1 < line.Length && line[i + 1] == '\\')
            {
                int close = line.IndexOf('}', i + 2);
                if (close > i)
                {
                    i = close + 1;
                    continue;
                }
            }

            sb.Append(ch);
            i++;
        }

        return DecodeHtmlEntities(sb.ToString()).Trim();
    }

    private static string DecodeHtmlEntities(string text)
    {
        if (!text.Contains('&', StringComparison.Ordinal))
        {
            return text;
        }

        StringBuilder sb = new(text.Length);
        int i = 0;

        while (i < text.Length)
        {
            if (text[i] == '&')
            {
                int semi = text.IndexOf(';', i + 1);
                if (semi > i && semi - i <= 8)
                {
                    ReadOnlySpan<char> entity = text.AsSpan(i + 1, semi - i - 1);
                    string? decoded = entity switch
                    {
                        "amp" => "&",
                        "lt" => "<",
                        "gt" => ">",
                        "quot" => "\"",
                        "apos" or "#39" => "'",
                        "nbsp" => " ",
                        _ => null
                    };

                    if (decoded is not null)
                    {
                        sb.Append(decoded);
                        i = semi + 1;
                        continue;
                    }
                }
            }

            sb.Append(text[i]);
            i++;
        }

        return sb.ToString();
    }
}
