using System;
using System.Collections.Generic;
using System.Linq;
using Windows.Storage;

namespace Screenbox.Core.Playback;

public sealed partial class MfSubtitleTrackList : SingleSelectTrackList<SubtitleTrack>, ISubtitleTrackList
{
    private readonly List<ExternalSubtitleEntry> _externalSubtitles = [];

    internal MfMediaPlayer? Player { get; set; }

    private sealed record ExternalSubtitleEntry(StorageFile File, SubtitleTrack Track);

    internal void Populate(IEnumerable<SubtitleTrack> embeddedTracks)
    {
        List<SubtitleTrack> externals = _externalSubtitles.Select(e => e.Track).ToList();
        TrackList.Clear();
        TrackList.AddRange(embeddedTracks);
        TrackList.AddRange(externals);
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
        ExternalSubtitleEntry? existing = _externalSubtitles.FirstOrDefault(x =>
            !string.IsNullOrEmpty(filePath) &&
            string.Equals(x.File.Path, filePath, StringComparison.OrdinalIgnoreCase));

        if (existing is not null)
        {
            if (select)
            {
                int idx = TrackList.FindIndex(t => ReferenceEquals(t, existing.Track));
                if (idx >= 0) SelectedIndex = idx;
            }
            return;
        }

        SubtitleTrack track = new($"ext:{_externalSubtitles.Count}", storageFile.Name);
        _externalSubtitles.Add(new ExternalSubtitleEntry(storageFile, track));
        TrackList.Add(track);

        if (select)
        {
            SelectedIndex = TrackList.Count - 1;
        }
    }
}
