using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Extensions.Logging;
using Screenbox.Core.Events;
using Windows.Devices.Enumeration;
using Windows.Foundation;
using Windows.Media.Core;
using Windows.Media.Playback;
using Windows.Storage;
using Windows.Storage.Streams;
using WinRT;

namespace Screenbox.Core.Playback;

/// <summary>
/// Pure native Windows Media Foundation (<c>IMFMediaEngineEx</c>) + <c>ISpatialAudioClient</c>
/// implementation of <see cref="IMediaPlayer"/>. No fallback playback engine is used.
/// </summary>
public sealed partial class MfMediaPlayer : IMediaPlayer, IDisposable
{
    public event TypedEventHandler<IMediaPlayer, EventArgs>? MediaEnded;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? MediaFailed;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? MediaOpened;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? IsMutedChanged;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? VolumeChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<IPlaybackItem?>>? PlaybackItemChanged;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? BufferingProgressChanged;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? BufferingStarted;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? BufferingEnded;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<TimeSpan>>? NaturalDurationChanged;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? NaturalVideoSizeChanged;
    public event TypedEventHandler<IMediaPlayer, EventArgs>? CanSeekChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<TimeSpan>>? PositionChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<ChapterCue?>>? ChapterChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<MediaPlaybackState>>? PlaybackStateChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<double>>? PlaybackRateChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<double>>? AudioDelayChanged;
    public event TypedEventHandler<IMediaPlayer, ValueChangedEventArgs<double>>? SubtitleDelayChanged;

    private static readonly Rect DefaultSourceRect = new(0, 0, 1, 1);

    private readonly ILogger? _logger;
    private readonly GCHandle _selfHandle;
    private nint _nativePlayer;
    private MfPlaybackItem? _playbackItem;
    private CancellationTokenSource? _openCts;
    private DeviceInformation? _audioDevice;
    private ChapterCue? _chapter;
    private MediaPlaybackState _playbackState = MediaPlaybackState.None;
    private TimeSpan _position = TimeSpan.Zero;
    private TimeSpan _naturalDuration = TimeSpan.Zero;
    private uint _naturalVideoWidth;
    private uint _naturalVideoHeight;
    private bool _canSeek;
    private bool _isDisposed;
    private double _subtitleDelay;
    private Rect _normalizedSourceRect = DefaultSourceRect;

    public bool IsSpatialAudioActive =>
        _nativePlayer != 0 && MediaFoundationInterop.IsSpatialAudioActive(_nativePlayer) != 0;

    public bool CanPause =>
        _nativePlayer != 0 && MediaFoundationInterop.CanPause(_nativePlayer) != 0;

    public bool CanSeek => _canSeek;

    public bool IsMuted
    {
        get => _nativePlayer != 0 && MediaFoundationInterop.GetMuted(_nativePlayer) != 0;
        set
        {
            if (_nativePlayer == 0) return;
            bool old = IsMuted;
            if (old == value) return;
            MediaFoundationInterop.SetMuted(_nativePlayer, value ? 1 : 0);
            IsMutedChanged?.Invoke(this, EventArgs.Empty);
        }
    }

    public bool IsLoopingEnabled
    {
        get => _nativePlayer != 0 && MediaFoundationInterop.GetLooping(_nativePlayer) != 0;
        set
        {
            if (_nativePlayer == 0) return;
            MediaFoundationInterop.SetLooping(_nativePlayer, value ? 1 : 0);
        }
    }

    public DeviceInformation? AudioDevice
    {
        get => _audioDevice;
        set
        {
            _audioDevice = value;
            if (_nativePlayer == 0) return;
            MediaFoundationInterop.SetAudioDevice(_nativePlayer, value?.Id);
        }
    }

    public MediaPlaybackState PlaybackState
    {
        get => _playbackState;
        private set
        {
            if (value == _playbackState) return;
            MediaPlaybackState old = _playbackState;
            _playbackState = value;
            if (value == MediaPlaybackState.Buffering)
            {
                BufferingStarted?.Invoke(this, EventArgs.Empty);
                BufferingProgressChanged?.Invoke(this, EventArgs.Empty);
            }
            else if (old == MediaPlaybackState.Buffering)
            {
                BufferingProgressChanged?.Invoke(this, EventArgs.Empty);
                BufferingEnded?.Invoke(this, EventArgs.Empty);
            }
            PlaybackStateChanged?.Invoke(this, new ValueChangedEventArgs<MediaPlaybackState>(value, old));
        }
    }

    public double BufferingProgress => PlaybackState == MediaPlaybackState.Buffering ? 0.5 : 1.0;

    public uint NaturalVideoHeight => _naturalVideoHeight;

    public uint NaturalVideoWidth => _naturalVideoWidth;

    public TimeSpan Position
    {
        get => _position;
        set
        {
            if (_nativePlayer == 0 || !_canSeek) return;
            if (value < TimeSpan.Zero) value = TimeSpan.Zero;
            if (_naturalDuration > TimeSpan.Zero && value > _naturalDuration) value = _naturalDuration;
            TimeSpan old = _position;
            _position = value;
            MediaFoundationInterop.Seek(_nativePlayer, value.Ticks);
            if (PlaybackState is MediaPlaybackState.Paused)
            {
                PositionChanged?.Invoke(this, new ValueChangedEventArgs<TimeSpan>(value, old));
            }
        }
    }

    public TimeSpan NaturalDuration => _naturalDuration;

    public ChapterCue? Chapter
    {
        get => _chapter;
        set
        {
            if (value == _chapter) return;
            ChapterCue? old = _chapter;
            _chapter = value;
            ChapterChanged?.Invoke(this, new ValueChangedEventArgs<ChapterCue?>(value, old));
        }
    }

    public double PlaybackRate
    {
        get => _nativePlayer != 0 ? MediaFoundationInterop.GetRate(_nativePlayer) : 1.0;
        set
        {
            if (_nativePlayer == 0) return;
            double old = PlaybackRate;
            if (Math.Abs(old - value) <= 0.0001) return;
            MediaFoundationInterop.SetRate(_nativePlayer, value);
            PlaybackRateChanged?.Invoke(this, new ValueChangedEventArgs<double>(value, old));
        }
    }

    public double AudioDelay
    {
        get => _nativePlayer != 0 ? MediaFoundationInterop.GetAudioDelayMs(_nativePlayer) : 0.0;
        set
        {
            if (_nativePlayer == 0) return;
            double old = AudioDelay;
            if (Math.Abs(old - value) <= 0.0001) return;
            MediaFoundationInterop.SetAudioDelayMs(_nativePlayer, value);
            AudioDelayChanged?.Invoke(this, new ValueChangedEventArgs<double>(value, old));
        }
    }

    public double SubtitleDelay
    {
        get => _subtitleDelay;
        set
        {
            if (Math.Abs(_subtitleDelay - value) <= 0.0001) return;
            double old = _subtitleDelay;
            _subtitleDelay = value;
            SubtitleDelayChanged?.Invoke(this, new ValueChangedEventArgs<double>(value, old));
        }
    }

    public Rect NormalizedSourceRect
    {
        get => _normalizedSourceRect;
        set
        {
            _normalizedSourceRect = value;
            if (_nativePlayer == 0) return;
            MediaFoundationInterop.SetSourceRect(_nativePlayer, value.X, value.Y, value.Width, value.Height);
        }
    }

    public double Volume
    {
        get => _nativePlayer != 0 ? MediaFoundationInterop.GetVolume(_nativePlayer) : 1.0;
        set
        {
            if (_nativePlayer == 0) return;
            double clamped = Math.Clamp(value, 0.0, 1.0);
            double old = Volume;
            if (Math.Abs(old - clamped) <= 0.0001) return;
            MediaFoundationInterop.SetVolume(_nativePlayer, clamped);
            VolumeChanged?.Invoke(this, EventArgs.Empty);
        }
    }

    public IPlaybackItem? PlaybackItem
    {
        get => _playbackItem;
        set
        {
            if (ReferenceEquals(_playbackItem, value)) return;
            IPlaybackItem? old = _playbackItem;

            CancelPendingOpen();

            if (_playbackItem is not null)
            {
                _playbackItem.AudioTracks.Player = null;
                _playbackItem.VideoTracks.Player = null;
                _playbackItem.SubtitleTracks.Player = null;
            }

            if (value is null)
            {
                _playbackItem = null;
                if (_nativePlayer != 0)
                {
                    MediaFoundationInterop.Close(_nativePlayer);
                }
            }
            else
            {
                if (value is not MfPlaybackItem mfItem)
                {
                    throw new NotSupportedException("Only MfPlaybackItem is supported by MfMediaPlayer.");
                }

                _playbackItem = mfItem;
                mfItem.AudioTracks.Player = this;
                mfItem.VideoTracks.Player = this;
                mfItem.SubtitleTracks.Player = this;
                StartOpenItem(mfItem);
            }

            PlaybackItemChanged?.Invoke(this, new ValueChangedEventArgs<IPlaybackItem?>(value, old));
        }
    }

    public unsafe MfMediaPlayer(ILogger? logger = null)
    {
        _logger = logger;
        _selfHandle = GCHandle.Alloc(this);

        MediaFoundationInterop.SbmfCallbacks callbacks = new()
        {
            UserData = GCHandle.ToIntPtr(_selfHandle),
            OnStateChanged = &OnNativeStateChanged,
            OnPositionChanged = &OnNativePositionChanged,
            OnDurationChanged = &OnNativeDurationChanged,
            OnVideoSizeChanged = &OnNativeVideoSizeChanged,
            OnCanSeekChanged = &OnNativeCanSeekChanged,
            OnMediaOpened = &OnNativeMediaOpened,
            OnMediaEnded = &OnNativeMediaEnded,
            OnMediaFailed = &OnNativeMediaFailed,
            OnLog = &OnNativeLog
        };

        nint nativePlayer = 0;
        int hr = MediaFoundationInterop.CreatePlayer(&callbacks, &nativePlayer);
        if (hr < 0 || nativePlayer == 0)
        {
            _selfHandle.Free();
            throw new InvalidOperationException($"Failed to initialize native Windows Media Foundation player (HRESULT 0x{hr:X8}).");
        }

        _nativePlayer = nativePlayer;
    }

    public void AttachSwapChainPanel(nint panelPtr, uint width, uint height, float scaleX, float scaleY)
    {
        if (_nativePlayer == 0 || panelPtr == 0) return;
        int hr = MediaFoundationInterop.AttachSwapChainPanel(_nativePlayer, panelPtr, width, height, scaleX, scaleY);
        if (hr < 0)
        {
            _logger?.LogError("Failed to attach SwapChainPanel to Media Foundation renderer: 0x{Hr:X8}", hr);
        }
    }

    public void ResizeSurface(uint width, uint height, float scaleX, float scaleY)
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.ResizeSurface(_nativePlayer, width, height, scaleX, scaleY);
    }

    public void SetVideoTransform(uint transform)
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.SetVideoTransform(_nativePlayer, transform);
    }

    internal void SelectNativeStream(int kind, int streamIndex)
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.SelectStream(_nativePlayer, kind, streamIndex);
    }

    public void Close()
    {
        PlaybackItem = null;
        if (_nativePlayer != 0)
        {
            MediaFoundationInterop.Close(_nativePlayer);
        }
    }

    public void Play()
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.Play(_nativePlayer);
    }

    public void Pause()
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.Pause(_nativePlayer);
    }

    public void StepForwardOneFrame()
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.StepFrame(_nativePlayer, 1);
    }

    public void StepBackwardOneFrame()
    {
        if (_nativePlayer == 0) return;
        MediaFoundationInterop.StepFrame(_nativePlayer, 0);
    }

    public void AddSubtitle(IStorageFile file, bool select = true)
    {
        _playbackItem?.SubtitleTracks.AddExternalSubtitle(file, select);
    }

    public bool NextChapter() => false;

    public bool PreviousChapter() => false;

    public bool TryTakeSnapshot(string destinationFolderPath, uint width = 0, uint height = 0)
    {
        if (_nativePlayer == 0 || string.IsNullOrWhiteSpace(destinationFolderPath))
        {
            return false;
        }

        string fileName = $"Screenbox_{DateTime.Now:yyyyMMdd_HHmmss_fff}.png";
        string fullPath = Path.Combine(destinationFolderPath, fileName);
        int hr = MediaFoundationInterop.TakeSnapshot(_nativePlayer, fullPath, width, height);
        return hr >= 0;
    }

    public void Dispose()
    {
        if (_isDisposed) return;
        _isDisposed = true;

        CancelPendingOpen();
        if (_nativePlayer != 0)
        {
            MediaFoundationInterop.DestroyPlayer(_nativePlayer);
            _nativePlayer = 0;
        }

        if (_selfHandle.IsAllocated)
        {
            _selfHandle.Free();
        }
    }

    private void CancelPendingOpen()
    {
        CancellationTokenSource? oldCts = Interlocked.Exchange(ref _openCts, null);
        oldCts?.Cancel();
        oldCts?.Dispose();
    }

    private void StartOpenItem(MfPlaybackItem item)
    {
        CancellationTokenSource cts = new();
        CancellationTokenSource? oldCts = Interlocked.Exchange(ref _openCts, cts);
        oldCts?.Cancel();
        oldCts?.Dispose();
        CancellationToken ct = cts.Token;

        Task.Run(async () =>
        {
            try
            {
                (string? url, IRandomAccessStream? stream, string? urlHint, string? contentType) =
                    await item.ResolveSourceAsync(ct).ConfigureAwait(false);
                if (ct.IsCancellationRequested || _nativePlayer == 0 || !ReferenceEquals(_playbackItem, item))
                {
                    return;
                }

                int hr = OpenResolvedSource(stream, url, urlHint, contentType);
                if (ct.IsCancellationRequested || !ReferenceEquals(_playbackItem, item))
                {
                    return;
                }

                if (hr >= 0)
                {
                    PopulateTracksFromNative(item);
                    item.MarkParsed();
                    MediaFoundationInterop.Play(_nativePlayer);
                }
            }
            catch (OperationCanceledException)
            {
            }
            catch (Exception ex)
            {
                _logger?.LogError(ex, "Failed to open media item with Windows Media Foundation.");
                if (!ct.IsCancellationRequested)
                {
                    MediaFailed?.Invoke(this, EventArgs.Empty);
                }
            }
        }, ct);
    }

    private int OpenResolvedSource(IRandomAccessStream? stream, string? url, string? urlHint, string? contentType)
    {
        if (stream is IWinRTObject winrtObj && winrtObj.NativeObject is not null)
        {
            return MediaFoundationInterop.OpenStream(_nativePlayer, winrtObj.NativeObject.ThisPtr, urlHint, contentType);
        }

        if (!string.IsNullOrEmpty(url))
        {
            return MediaFoundationInterop.OpenUrl(_nativePlayer, url);
        }

        return unchecked((int)0x80070057);
    }

    private unsafe void PopulateTracksFromNative(MfPlaybackItem item)
    {
        if (_nativePlayer == 0) return;

        int count = MediaFoundationInterop.GetTrackCount(_nativePlayer);
        List<AudioTrack> audioTracks = [];
        List<VideoTrack> videoTracks = [];
        List<SubtitleTrack> subtitleTracks = [];

        for (int i = 0; i < count; i++)
        {
            MediaFoundationInterop.SbmfTrackInfo info = default;
            if (MediaFoundationInterop.GetTrackInfo(_nativePlayer, i, &info) == 0)
            {
                continue;
            }

            string id = info.StreamIndex.ToString();
            string name = MediaFoundationInterop.ReadFixedString(info.Name, 128);
            string lang = MediaFoundationInterop.ReadFixedString(info.Language, 32);
            string codec = MediaFoundationInterop.ReadFixedString(info.Codec, 64);

            string displayName = !string.IsNullOrWhiteSpace(name)
                ? name
                : !string.IsNullOrWhiteSpace(codec)
                    ? codec
                    : $"Track {info.StreamIndex}";

            switch (info.Kind)
            {
                case MediaFoundationInterop.TrackAudio:
                    audioTracks.Add(new AudioTrack(id, displayName, displayName, lang));
                    break;
                case MediaFoundationInterop.TrackVideo:
                    videoTracks.Add(new VideoTrack(id, displayName, displayName, lang));
                    break;
                case MediaFoundationInterop.TrackSubtitle:
                    subtitleTracks.Add(new SubtitleTrack(id, displayName, lang));
                    break;
            }
        }

        item.Duration = _naturalDuration > TimeSpan.Zero ? _naturalDuration : null;
        item.AudioTracks.Populate(audioTracks);
        item.VideoTracks.Populate(videoTracks);
        item.SubtitleTracks.Populate(subtitleTracks);
    }

    private static MediaPlaybackState MapState(int state) => state switch
    {
        MediaFoundationInterop.StateOpening => MediaPlaybackState.Opening,
        MediaFoundationInterop.StateBuffering => MediaPlaybackState.Buffering,
        MediaFoundationInterop.StatePlaying => MediaPlaybackState.Playing,
        MediaFoundationInterop.StatePaused => MediaPlaybackState.Paused,
        _ => MediaPlaybackState.None
    };

    private static MfMediaPlayer? FromHandle(nint userData)
    {
        if (userData == 0) return null;
        GCHandle handle = GCHandle.FromIntPtr(userData);
        return handle.IsAllocated ? handle.Target as MfMediaPlayer : null;
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeStateChanged(nint userData, int state)
    {
        if (FromHandle(userData) is { } player)
        {
            player.PlaybackState = MapState(state);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativePositionChanged(nint userData, long position100ns)
    {
        if (FromHandle(userData) is { } player)
        {
            TimeSpan old = player._position;
            TimeSpan next = TimeSpan.FromTicks(Math.Max(0, position100ns));
            player._position = next;
            player.PositionChanged?.Invoke(player, new ValueChangedEventArgs<TimeSpan>(next, old));
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeDurationChanged(nint userData, long duration100ns)
    {
        if (FromHandle(userData) is { } player)
        {
            TimeSpan old = player._naturalDuration;
            TimeSpan next = TimeSpan.FromTicks(Math.Max(0, duration100ns));
            player._naturalDuration = next;
            if (player._playbackItem is not null)
            {
                player._playbackItem.Duration = next > TimeSpan.Zero ? next : null;
            }
            player.NaturalDurationChanged?.Invoke(player, new ValueChangedEventArgs<TimeSpan>(next, old));
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeVideoSizeChanged(nint userData, uint width, uint height)
    {
        if (FromHandle(userData) is { } player)
        {
            player._naturalVideoWidth = width;
            player._naturalVideoHeight = height;
            player.NaturalVideoSizeChanged?.Invoke(player, EventArgs.Empty);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeCanSeekChanged(nint userData, int canSeek)
    {
        if (FromHandle(userData) is { } player)
        {
            player._canSeek = canSeek != 0;
            player.CanSeekChanged?.Invoke(player, EventArgs.Empty);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeMediaOpened(nint userData)
    {
        if (FromHandle(userData) is { } player)
        {
            if (player._playbackItem is { } item)
            {
                player.PopulateTracksFromNative(item);
            }
            player.MediaOpened?.Invoke(player, EventArgs.Empty);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnNativeMediaEnded(nint userData)
    {
        if (FromHandle(userData) is { } player)
        {
            player.MediaEnded?.Invoke(player, EventArgs.Empty);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeMediaFailed(nint userData, int hr, char* message)
    {
        if (FromHandle(userData) is { } player)
        {
            string msg = message != null ? Marshal.PtrToStringUni((nint)message) ?? string.Empty : string.Empty;
            player._logger?.LogError("Media Foundation failure 0x{Hr:X8}: {Message}", hr, msg);
            player.MediaFailed?.Invoke(player, EventArgs.Empty);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe void OnNativeLog(nint userData, int level, char* message)
    {
        if (FromHandle(userData) is { } player && message != null)
        {
            string msg = Marshal.PtrToStringUni((nint)message) ?? string.Empty;
            player._logger?.LogDebug("MF[{Level}]: {Message}", level, msg);
        }
    }
}
