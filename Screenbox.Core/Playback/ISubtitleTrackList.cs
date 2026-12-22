using System;
using System.Threading;
using System.Threading.Tasks;
using Windows.Storage;

namespace Screenbox.Core.Playback;

public interface ISubtitleTrackList : ISingleSelectMediaTrackList<SubtitleTrack>
{
    event EventHandler? ActiveSubtitleChanged;

    void AddExternalSubtitle(IStorageFile file, bool select = true);

    Task AddExternalSubtitleAsync(Uri uri, string? label = null, bool select = true, CancellationToken cancellationToken = default);

    string GetActiveSubtitleText(TimeSpan position, double delayMs);
}
