using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using Windows.Storage;

namespace Screenbox.Core.Playback;

public sealed partial class MfSubtitleTrackList : SingleSelectTrackList<SubtitleTrack>, ISubtitleTrackList
{
    public event EventHandler? ActiveSubtitleChanged;

    private readonly object _syncRoot = new();
    private readonly List<ExternalSubtitleEntry> _externalSubtitles = [];

    internal MfMediaPlayer? Player { get; set; }

    private sealed class ExternalSubtitleEntry
    {
        public ExternalSubtitleEntry(string key, SubtitleTrack track, IReadOnlyList<SubtitleCue>? cues = null)
        {
            Key = key;
            Track = track;
            Cues = cues;
        }

        public string Key { get; }
        public SubtitleTrack Track { get; }
        public IReadOnlyList<SubtitleCue>? Cues { get; set; }
    }

    internal void Populate(IEnumerable<SubtitleTrack> embeddedTracks)
    {
        lock (_syncRoot)
        {
            List<SubtitleTrack> externals = _externalSubtitles.Select(e => e.Track).ToList();
            TrackList.Clear();
            TrackList.AddRange(embeddedTracks);
            TrackList.AddRange(externals);
        }
    }

    internal void Detach()
    {
        Player = null;
    }

    [DynamicWindowsRuntimeCast(typeof(StorageFile))]
    public void AddExternalSubtitle(IStorageFile file, bool select = true)
    {
        if (file is not StorageFile storageFile)
        {
            return;
        }

        string filePath = storageFile.Path;
        ExternalSubtitleEntry? entryToLoad = null;
        int indexToSelect = -1;

        lock (_syncRoot)
        {
            ExternalSubtitleEntry? existing = !string.IsNullOrEmpty(filePath)
                ? _externalSubtitles.FirstOrDefault(x => string.Equals(x.Key, filePath, StringComparison.OrdinalIgnoreCase))
                : null;

            if (existing is not null)
            {
                if (select)
                {
                    indexToSelect = TrackList.FindIndex(t => ReferenceEquals(t, existing.Track));
                }
            }
            else
            {
                SubtitleTrack track = new($"ext:{_externalSubtitles.Count}", storageFile.Name);
                entryToLoad = new ExternalSubtitleEntry(filePath, track);
                _externalSubtitles.Add(entryToLoad);
                TrackList.Add(track);

                if (select)
                {
                    indexToSelect = TrackList.Count - 1;
                }
            }
        }

        if (indexToSelect >= 0)
        {
            SelectedIndex = indexToSelect;
        }

        if (entryToLoad is not null)
        {
            _ = LoadFileCuesAsync(entryToLoad, storageFile);
        }
        else if (indexToSelect >= 0)
        {
            ActiveSubtitleChanged?.Invoke(this, EventArgs.Empty);
        }
    }

    public async Task AddExternalSubtitleAsync(Uri uri, string? label = null, bool select = true, CancellationToken cancellationToken = default)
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

        string key = uri.AbsoluteUri;
        int existingIndex = -1;
        bool alreadyExists = false;

        lock (_syncRoot)
        {
            ExternalSubtitleEntry? existing = _externalSubtitles.FirstOrDefault(x =>
                string.Equals(x.Key, key, StringComparison.OrdinalIgnoreCase));
            if (existing is not null)
            {
                alreadyExists = true;
                if (select)
                {
                    existingIndex = TrackList.FindIndex(t => ReferenceEquals(t, existing.Track));
                }
            }
        }

        if (alreadyExists)
        {
            if (existingIndex >= 0)
            {
                SelectedIndex = existingIndex;
                ActiveSubtitleChanged?.Invoke(this, EventArgs.Empty);
            }
            return;
        }

        string content = await ExternalSubtitleParser.LoadFromUriAsync(uri, cancellationToken);
        IReadOnlyList<SubtitleCue> cues = ExternalSubtitleParser.Parse(content);
        if (cues.Count == 0)
        {
            throw new InvalidDataException("No valid SRT or WebVTT subtitle cues were found at the provided URL.");
        }

        string trackLabel = !string.IsNullOrWhiteSpace(label) ? label!.Trim() : GetLabelFromUri(uri);
        int indexToSelect = -1;

        lock (_syncRoot)
        {
            ExternalSubtitleEntry? existing = _externalSubtitles.FirstOrDefault(x =>
                string.Equals(x.Key, key, StringComparison.OrdinalIgnoreCase));
            if (existing is not null)
            {
                existing.Cues = cues;
                if (select)
                {
                    indexToSelect = TrackList.FindIndex(t => ReferenceEquals(t, existing.Track));
                }
            }
            else
            {
                SubtitleTrack track = new($"ext:{_externalSubtitles.Count}", trackLabel);
                _externalSubtitles.Add(new ExternalSubtitleEntry(key, track, cues));
                TrackList.Add(track);

                if (select)
                {
                    indexToSelect = TrackList.Count - 1;
                }
            }
        }

        if (indexToSelect >= 0)
        {
            SelectedIndex = indexToSelect;
        }

        ActiveSubtitleChanged?.Invoke(this, EventArgs.Empty);
    }

    public string GetActiveSubtitleText(TimeSpan position, double delayMs)
    {
        IReadOnlyList<SubtitleCue>? cues = null;

        lock (_syncRoot)
        {
            int selectedIndex = SelectedIndex;
            if (selectedIndex < 0 || selectedIndex >= TrackList.Count)
            {
                return string.Empty;
            }

            SubtitleTrack selectedTrack = TrackList[selectedIndex];
            for (int i = 0; i < _externalSubtitles.Count; i++)
            {
                if (ReferenceEquals(_externalSubtitles[i].Track, selectedTrack))
                {
                    cues = _externalSubtitles[i].Cues;
                    break;
                }
            }
        }

        if (cues is null || cues.Count == 0)
        {
            return string.Empty;
        }

        double safeDelayMs = double.IsFinite(delayMs) ? delayMs : 0.0;
        // Positive delay shifts subtitles later, so look up an earlier cue time.
        TimeSpan adjustedPosition = position - TimeSpan.FromMilliseconds(safeDelayMs);
        return ExternalSubtitleParser.FindActiveCueText(cues, adjustedPosition);
    }

    private async Task LoadFileCuesAsync(ExternalSubtitleEntry entry, StorageFile file)
    {
        try
        {
            string content = await ExternalSubtitleParser.LoadFromFileAsync(file).ConfigureAwait(false);
            IReadOnlyList<SubtitleCue> cues = ExternalSubtitleParser.Parse(content);
            if (cues.Count == 0)
            {
                return;
            }

            lock (_syncRoot)
            {
                entry.Cues = cues;
            }

            ActiveSubtitleChanged?.Invoke(this, EventArgs.Empty);
        }
        catch
        {
            // Keep track entry intact without throwing from background loading.
        }
    }

    private static string GetLabelFromUri(Uri uri)
    {
        try
        {
            string fileName = Path.GetFileName(uri.AbsolutePath);
            if (!string.IsNullOrWhiteSpace(fileName))
            {
                string unescaped = Uri.UnescapeDataString(fileName).Trim();
                if (!string.IsNullOrWhiteSpace(unescaped))
                {
                    return unescaped;
                }
            }
        }
        catch (UriFormatException)
        {
            // Fall through to default label.
        }

        return "Online subtitle";
    }
}
