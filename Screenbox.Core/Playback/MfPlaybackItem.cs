using System;
using System.Collections.Generic;
using System.IO;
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

    internal async Task<(string? Url, IRandomAccessStream? Stream, string? UrlHint, string? ContentType)> ResolveSourceAsync(CancellationToken cancellationToken = default)
    {
        switch (Source)
        {
            case IFileMediaSource fileSource when fileSource.TryGetStorageFile(out StorageFile? storageFile):
                _stream?.Dispose();
                _stream = await storageFile.OpenReadAsync().AsTask(cancellationToken);
                (string urlHint, string? contentType) = BuildStreamHints(storageFile);
                return (null, _stream, urlHint, contentType);

            case IFileMediaSource fileSource:
                return (fileSource.Path, null, null, null);

            case IUriMediaSource uriSource:
                return (uriSource.Uri.AbsoluteUri, null, null, null);

            default:
                throw new NotSupportedException($"Unsupported media source type: {Source.GetType().Name}");
        }
    }

    private static (string UrlHint, string? ContentType) BuildStreamHints(StorageFile storageFile)
    {
        string ext = !string.IsNullOrWhiteSpace(storageFile.FileType)
            ? storageFile.FileType.ToLowerInvariant()
            : Path.GetExtension(storageFile.Name).ToLowerInvariant();

        if (ext == ".alac")
        {
            // Windows registers the MP4/M4A byte-stream handler for ALAC-in-MP4 streams.
            return ("stream://media.m4a", "audio/mp4");
        }

        string? contentType = ext switch
        {
            ".flac" => "audio/flac",
            ".m4a" or ".m4b" => "audio/mp4",
            ".wav" => "audio/wav",
            ".mp3" => "audio/mpeg",
            ".aac" or ".adts" => "audio/aac",
            ".wma" => "audio/x-ms-wma",
            ".ogg" or ".oga" => "audio/ogg",
            ".opus" => "audio/opus",
            ".mp4" or ".m4v" => "video/mp4",
            ".mkv" => "video/x-matroska",
            ".webm" => "video/webm",
            _ => null
        };

        if (string.IsNullOrEmpty(contentType))
        {
            string fileContentType = storageFile.ContentType;
            if (!string.IsNullOrWhiteSpace(fileContentType) &&
                !string.Equals(fileContentType, "application/octet-stream", StringComparison.OrdinalIgnoreCase))
            {
                contentType = fileContentType;
            }
        }

        // Use a synthetic stream URL carrying only the extension so special characters
        // (#, ?, %, spaces) in the real filename never break Media Foundation URL parsing.
        string urlHint = !string.IsNullOrEmpty(ext) && ext.StartsWith('.')
            ? $"stream://media{ext}"
            : "stream://media";

        return (urlHint, contentType);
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
