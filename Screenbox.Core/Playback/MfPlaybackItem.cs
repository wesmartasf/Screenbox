using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;
using Screenbox.Core.MediaSources;
using Windows.Media.Core;
using Windows.Storage;
using Windows.Storage.Streams;
using IMediaSource = Screenbox.Core.MediaSources.IMediaSource;

namespace Screenbox.Core.Playback;

public sealed partial class MfPlaybackItem : IPlaybackItem
{
    public IMediaSource Source { get; }

    public TimeSpan? Duration { get; internal set; }

    public MfAudioTrackList AudioTracks { get; } = new();

    public MfVideoTrackList VideoTracks { get; } = new();

    public MfSubtitleTrackList SubtitleTracks { get; } = new();

    public IReadOnlyList<ChapterCue> Chapters { get; } = Array.Empty<ChapterCue>();

    ISingleSelectMediaTrackList<AudioTrack> IPlaybackItem.AudioTracks => AudioTracks;

    ISingleSelectMediaTrackList<VideoTrack> IPlaybackItem.VideoTracks => VideoTracks;

    ISubtitleTrackList IPlaybackItem.SubtitleTracks => SubtitleTracks;

    private readonly TaskCompletionSource<bool> _parsedTcs = new(TaskCreationOptions.RunContinuationsAsynchronously);
    private IRandomAccessStream? _stream;
    private bool _isDisposed;

    public MfPlaybackItem(IMediaSource source)
    {
        Source = source ?? throw new ArgumentNullException(nameof(source));
    }

    internal async Task<(string? Url, IRandomAccessStream? Stream)> ResolveSourceAsync(CancellationToken cancellationToken = default)
    {
        switch (Source)
        {
            case IFileMediaSource fileSource when fileSource.TryGetStorageFile(out StorageFile? storageFile):
                _stream?.Dispose();
                _stream = await storageFile.OpenReadAsync().AsTask(cancellationToken);
                return (null, _stream);

            case IFileMediaSource fileSource:
                return (fileSource.Path, null);

            case IUriMediaSource uriSource:
                return (uriSource.Uri.AbsoluteUri, null);

            default:
                throw new NotSupportedException($"Unsupported media source type: {Source.GetType().Name}");
        }
    }

    internal void MarkParsed()
    {
        _parsedTcs.TrySetResult(true);
    }

    public async Task WaitForParsedAsync(TimeSpan timeout, CancellationToken cancellationToken = default)
    {
        if (_parsedTcs.Task.IsCompleted)
        {
            return;
        }

        Task completed = await Task.WhenAny(_parsedTcs.Task, Task.Delay(timeout, cancellationToken));
        if (completed != _parsedTcs.Task)
        {
            cancellationToken.ThrowIfCancellationRequested();
        }
    }

    public Task<IReadOnlyList<ExpandedMediaItem>> ExpandSubItemsAsync(TimeSpan timeout, CancellationToken cancellationToken = default)
    {
        return Task.FromResult<IReadOnlyList<ExpandedMediaItem>>(Array.Empty<ExpandedMediaItem>());
    }

    public void Dispose()
    {
        if (_isDisposed) return;
        _isDisposed = true;

        AudioTracks.Detach();
        VideoTracks.Detach();
        SubtitleTracks.Detach();
        _stream?.Dispose();
        _stream = null;
        _parsedTcs.TrySetResult(false);
        GC.SuppressFinalize(this);
    }
}
