using System;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Extensions.Logging;
using Screenbox.Core.Enums;
using Screenbox.Core.MediaSources;
using Screenbox.Core.Models;
using Screenbox.Core.Playback;
using Windows.Storage;
using Windows.Storage.Streams;
using WinRT;

namespace Screenbox.Core.Services;

/// <summary>
/// Playback metadata service backed by native Windows Media Foundation (<c>IMFSourceReader</c> + <c>IPropertyStore</c>).
/// </summary>
public sealed unsafe class MfMetadataService : IPlaybackMetadataService
{
    private readonly ILogger<MfMetadataService> _logger;

    public MfMetadataService(ILogger<MfMetadataService> logger)
    {
        _logger = logger;
    }

    /// <inheritdoc/>
    public async Task<MediaInfo?> GetMediaInfoAsync(IPlaybackItem item, CancellationToken cancellationToken = default)
    {
        ArgumentNullException.ThrowIfNull(item);
        if (item is not MfPlaybackItem mfItem)
        {
            throw new NotSupportedException("Only MfPlaybackItem is supported.");
        }

        try
        {
            cancellationToken.ThrowIfCancellationRequested();
            MediaFoundationInterop.SbmfMediaInfo nativeInfo = default;
            int hr;

            switch (mfItem.Source)
            {
                case IFileMediaSource fileSource when fileSource.TryGetStorageFile(out StorageFile? storageFile):
                {
                    using IRandomAccessStream stream = await storageFile.OpenReadAsync().AsTask(cancellationToken);
                    if (stream is IWinRTObject winrtObj && winrtObj.NativeObject is not null)
                    {
                        hr = MediaFoundationInterop.ProbeStream(winrtObj.NativeObject.ThisPtr, &nativeInfo);
                    }
                    else
                    {
                        return null;
                    }
                    break;
                }

                case IFileMediaSource fileSource:
                    hr = MediaFoundationInterop.ProbeUrl(fileSource.Path, &nativeInfo);
                    break;

                case IUriMediaSource uriSource:
                    hr = MediaFoundationInterop.ProbeUrl(uriSource.Uri.AbsoluteUri, &nativeInfo);
                    break;

                default:
                    return null;
            }

            if (hr < 0)
            {
                _logger.LogWarning("Media Foundation metadata probe failed with HRESULT 0x{Hr:X8}.", hr);
                return null;
            }

            TimeSpan duration = nativeInfo.Duration100ns > 0
                ? TimeSpan.FromTicks(nativeInfo.Duration100ns)
                : TimeSpan.Zero;

            MediaPlaybackType mediaType = nativeInfo.HasVideo != 0
                ? MediaPlaybackType.Video
                : nativeInfo.HasAudio != 0
                    ? MediaPlaybackType.Music
                    : MediaPlaybackType.Unknown;

            string title = MediaFoundationInterop.ReadFixedString(nativeInfo.Title, 256);
            string artist = MediaFoundationInterop.ReadFixedString(nativeInfo.Artist, 256);
            string album = MediaFoundationInterop.ReadFixedString(nativeInfo.Album, 256);
            string albumArtist = MediaFoundationInterop.ReadFixedString(nativeInfo.AlbumArtist, 256);
            string genre = MediaFoundationInterop.ReadFixedString(nativeInfo.Genre, 128);
            string description = MediaFoundationInterop.ReadFixedString(nativeInfo.Description, 512);

            MusicInfo musicInfo = new()
            {
                Title = title,
                Artist = artist,
                Album = album,
                AlbumArtist = albumArtist,
                Genre = genre,
                TrackNumber = nativeInfo.TrackNumber,
                Year = nativeInfo.Year,
                Duration = duration,
                Bitrate = nativeInfo.AudioBitrate
            };

            VideoInfo videoInfo = new()
            {
                Title = title,
                Subtitle = description,
                Year = nativeInfo.Year,
                Duration = duration,
                Width = nativeInfo.VideoWidth,
                Height = nativeInfo.VideoHeight,
                Bitrate = nativeInfo.VideoBitrate
            };

            return new MediaInfo(mediaType, musicInfo, videoInfo);
        }
        catch (OperationCanceledException)
        {
            return null;
        }
        catch (Exception ex)
        {
            _logger.LogError(ex, "Failed to extract media metadata from Windows Media Foundation.");
            return null;
        }
    }
}
