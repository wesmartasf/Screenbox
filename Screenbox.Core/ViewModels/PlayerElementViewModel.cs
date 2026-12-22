using System;
using System.Threading;
using System.Threading.Tasks;
using CommunityToolkit.Mvvm.ComponentModel;
using CommunityToolkit.Mvvm.Messaging;
using CommunityToolkit.WinUI;
using Microsoft.Extensions.Logging;
using Screenbox.Core.Contexts;
using Screenbox.Core.Enums;
using Screenbox.Core.Events;
using Screenbox.Core.Helpers;
using Screenbox.Core.Messages;
using Screenbox.Core.Playback;
using Screenbox.Core.Services;
using Windows.Foundation;
using Windows.Graphics.Display;
using Windows.Media;
using Windows.Media.Playback;
using Windows.System;
using Windows.UI.Input;


namespace Screenbox.Core.ViewModels;

public sealed partial class PlayerElementViewModel : ObservableRecipient,
    IRecipient<ChangeAspectRatioMessage>,
    IRecipient<ChangeVideoTransformMessage>
{
    private const double GestureStepAmount = 5.0;

    private enum SlideOrientation
    {
        None,
        Horizontal,
        Vertical
    }

    public event EventHandler<EventArgs>? ClearViewRequested;

    private IMediaPlayer? MediaPlayer
    {
        get => _playerContext.MediaPlayer;
        set => _playerContext.MediaPlayer = value;
    }

    public bool IsHolding { get; private set; }

    [ObservableProperty]
    [NotifyPropertyChangedFor(nameof(SwapChainTransform))]
    public partial VideoTransform VideoTransform { get; set; }

    /// <summary>
    /// Gets the raw transform value (0-7) passed to the D3D11 Video Processor.
    /// </summary>
    public uint SwapChainTransform => (uint)VideoTransform;

    private readonly PlayerContext _playerContext;
    private readonly IPlayerService _playerService;
    private readonly ISystemMediaTransportControlsService _transportControlsService;
    private readonly PlayerSettingsContext _playerSettings;
    private readonly DispatcherQueue _dispatcherQueue;
    private readonly DispatcherQueueTimer _clickTimer;
    private readonly DispatcherQueueTimer _pointerWheelTimer;
    private readonly DisplayRequestTracker _requestTracker;
    private readonly ILogger<PlayerElementViewModel> _logger;
    private Size _viewSize;
    private Size _aspectRatio;
    private TimeSpan _timeBeforeManipulation;
    private double _playbackRateBeforeHold;
    private SlideOrientation _slideOrientation;
    private double _rawPixelsPerViewPixel = 1.0;

    public PlayerElementViewModel(
        PlayerContext playerContext,
        IPlayerService playerService,
        PlayerSettingsContext playerSettings,
        ISystemMediaTransportControlsService transportControlsService,
        ILogger<PlayerElementViewModel> logger)
    {
        _playerContext = playerContext;
        _playerService = playerService;
        _playerSettings = playerSettings;
        _transportControlsService = transportControlsService;
        _logger = logger;
        _dispatcherQueue = DispatcherQueue.GetForCurrentThread();
        _clickTimer = _dispatcherQueue.CreateTimer();
        _pointerWheelTimer = _dispatcherQueue.CreateTimer();
        _requestTracker = new DisplayRequestTracker();

        transportControlsService.TransportControls.ButtonPressed += TransportControlsOnButtonPressed;
        transportControlsService.TransportControls.PlaybackPositionChangeRequested += TransportControlsOnPlaybackPositionChangeRequested;

        Messenger.Register<ChangeAspectRatioMessage>(this);
        Messenger.Register<ChangeVideoTransformMessage>(this);
    }

    public void Receive(ChangeAspectRatioMessage message)
    {
        _aspectRatio = message.Value;
        SetCropGeometry(message.Value);
    }

    public void Receive(ChangeVideoTransformMessage message)
    {
        VideoTransform = message.Value;
        UpdateVideoTransform((uint)message.Value);
        SetCropGeometry(_aspectRatio);
    }

    public void Initialize(string[] swapChainOptions)
    {
        IMediaPlayer? oldPlayer = MediaPlayer;
        if (oldPlayer != null)
        {
            oldPlayer.PlaybackStateChanged -= OnPlaybackStateChanged;
            oldPlayer.PositionChanged -= OnPositionChanged;
            oldPlayer.MediaFailed -= OnMediaFailed;
            oldPlayer.PlaybackItemChanged -= OnPlaybackItemChanged;
            MediaPlayer = null;
            Task.Run(() => _playerService.DisposePlayer(oldPlayer));
        }

        try
        {
            // Initialize on the UI thread so ISwapChainPanelNative::SetSwapChain
            // attaches cleanly to the XAML SwapChainPanel without cross-apartment errors.
            IMediaPlayer player = _playerService.Initialize(swapChainOptions);
            if (player is not MfMediaPlayer mfMediaPlayer)
            {
                throw new InvalidOperationException("PlayerService must return an MfMediaPlayer instance.");
            }

            mfMediaPlayer.SetVideoTransform((uint)VideoTransform);
            mfMediaPlayer.PlaybackStateChanged += OnPlaybackStateChanged;
            mfMediaPlayer.PositionChanged += OnPositionChanged;
            mfMediaPlayer.MediaFailed += OnMediaFailed;
            mfMediaPlayer.PlaybackItemChanged += OnPlaybackItemChanged;
            MediaPlayer = mfMediaPlayer;
        }
        catch (Exception ex)
        {
            _logger.LogError(ex, "Failed to initialize Windows Media Foundation player.");
            Messenger.Send(new NotificationMessage(NotificationLevel.Error, NotificationKind.InitializationFailed, message: ex.Message));
        }
    }

    public void UpdateSurface(uint width, uint height, float scaleX, float scaleY)
    {
        if (MediaPlayer is MfMediaPlayer mfMediaPlayer)
        {
            mfMediaPlayer.ResizeSurface(width, height, scaleX, scaleY);
        }
    }

    public void UpdateVideoTransform(uint transform)
    {
        if (MediaPlayer is MfMediaPlayer mfMediaPlayer)
        {
            mfMediaPlayer.SetVideoTransform(transform);
        }
    }

    public void UpdatePlayerViewSize(Size size)
    {
        _viewSize = size;
        SetCropGeometry(_aspectRatio);

        try
        {
            var displayInfo = DisplayInformation.GetForCurrentView();
            _rawPixelsPerViewPixel = displayInfo.RawPixelsPerViewPixel;
        }
        catch (Exception e)
        {
            _rawPixelsPerViewPixel = 1.0;
            _logger.LogError(e, "Failed to query the current display information.");
        }
    }

    public void OnClick()
    {
        if (_playerSettings.GestureTap is PlaybackActionKind.None || MediaPlayer?.PlaybackItem == null)
        {
            return;
        }

        if (_clickTimer.IsRunning)
        {
            _clickTimer.Stop();
            return;
        }

        _clickTimer.Debounce(() => ProcessPlayerGesture(_playerSettings.GestureTap, GestureStepAmount), TimeSpan.FromMilliseconds(200));
    }

    public void OnManipulationCompleted()
    {
        _slideOrientation = SlideOrientation.None;
        Messenger.Send(new OverrideControlsHideDelayMessage(100));
        Messenger.Send(new TimeChangeOverrideMessage(false));
    }

    /// <summary>
    /// Interprets a pointer wheel input and requests changes to the current playback.
    /// </summary>
    public void ProcessPointerWheelInput(int delta, bool isHorizontal, bool? isTouchpad = null)
    {
        if (!isHorizontal)
        {
            bool touchpad = isTouchpad ?? TouchpadHelper.IsTouchpadDelta(delta);
            int volumeStep = touchpad ? (delta < 0 ? 2 : -2) : (delta > 0 ? 2 : -2);
            int volume = Messenger.Send(new ChangeVolumeRequestMessage(volumeStep, true));
            Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.Volume, value: volume).ShowMessage());
        }
        else if (MediaPlayer?.CanSeek ?? false)
        {
            _pointerWheelTimer.Debounce(() => _timeBeforeManipulation = MediaPlayer.Position, TimeSpan.FromSeconds(1), true);
            Messenger.Send(new TimeChangeOverrideMessage(true));
            var seekAmount = -(delta / 12.0);
            seekAmount = Math.Abs(seekAmount) < 0.5 ? Math.Sign(seekAmount) * 0.5 : seekAmount;
            var newTime = Messenger.Send(new ChangeTimeRequestMessage(TimeSpan.FromSeconds(seekAmount), true)).Response.NewPosition;
            UpdateTimeStatusMessage(newTime);
        }
    }

    public void ProcessSwipeGesture(Point cumulative)
    {
        const double SwipeThreshold = 100.0;

        if (IsHolding) return;

        double absoluteCumulativeX = Math.Abs(cumulative.X);
        double absoluteCumulativeY = Math.Abs(cumulative.Y);
        var gesture = PlaybackActionKind.None;

        if (absoluteCumulativeX > absoluteCumulativeY && absoluteCumulativeX >= SwipeThreshold && !_playerSettings.GestureSlideHorizontal)
        {
            gesture = cumulative.X > 0 ? _playerSettings.GestureSwipeRight : _playerSettings.GestureSwipeLeft;
        }
        else if (absoluteCumulativeY > absoluteCumulativeX && absoluteCumulativeY >= SwipeThreshold && !_playerSettings.GestureSlideVertical)
        {
            gesture = cumulative.Y > 0 ? _playerSettings.GestureSwipeDown : _playerSettings.GestureSwipeUp;
        }

        if (gesture is PlaybackActionKind.None) return;

        ProcessPlayerGesture(gesture, GestureStepAmount);
    }

    public void ProcessSlideGesture(Point delta, Point cumulative)
    {
        const double HorizontalStepAmountPerPixel = 200;
        const double VerticalStepAmountPerPixel = 1;

        if (IsHolding) return;

        double absCumulativeX = Math.Abs(cumulative.X);
        double absCumulativeY = Math.Abs(cumulative.Y);

        if (_slideOrientation is SlideOrientation.None)
        {
            if (absCumulativeY > absCumulativeX && absCumulativeY >= 50 && _playerSettings.GestureSlideVertical)
            {
                _slideOrientation = SlideOrientation.Vertical;
            }
            else if (absCumulativeX > absCumulativeY && absCumulativeX >= 50 && _playerSettings.GestureSlideHorizontal)
            {
                _slideOrientation = SlideOrientation.Horizontal;
                if (MediaPlayer != null)
                    _timeBeforeManipulation = MediaPlayer.Position;
            }
        }

        if (_slideOrientation is SlideOrientation.Vertical)
        {
            int volume = Messenger.Send(new ChangeVolumeRequestMessage((int)-(VerticalStepAmountPerPixel / _rawPixelsPerViewPixel * delta.Y), true));
            Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.Volume, value: volume).ShowMessage());
        }
        else if (_slideOrientation is SlideOrientation.Horizontal && (MediaPlayer?.CanSeek ?? false))
        {
            Messenger.Send(new TimeChangeOverrideMessage(true));
            TimeSpan timeChange = TimeSpan.FromMilliseconds(HorizontalStepAmountPerPixel / _rawPixelsPerViewPixel * delta.X);
            TimeSpan newTime = Messenger.Send(new ChangeTimeRequestMessage(timeChange, true)).Response.NewPosition;
            UpdateTimeStatusMessage(newTime);
        }
    }

    public void ProcessHoldingGesture(HoldingState holdingState)
    {
        const double HoldingSpeed = 2.0;

        if (!_playerSettings.GesturePressAndHold || MediaPlayer is null) return;
        if (!IsHolding && MediaPlayer.PlaybackState is MediaPlaybackState.Paused) return;

        switch (holdingState)
        {
            case HoldingState.Started when !IsHolding:
                _playbackRateBeforeHold = MediaPlayer.PlaybackRate;
                double effectiveHoldingSpeed = MediaPlayer.PlaybackRate >= HoldingSpeed ? HoldingSpeed * 2.0 : HoldingSpeed;
                if (MediaPlayer.PlaybackRate != effectiveHoldingSpeed)
                {
                    Messenger.Send(new ChangePlaybackRateRequestMessage(effectiveHoldingSpeed));
                    Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.RateUp, value: effectiveHoldingSpeed).SetDuration(Timeout.InfiniteTimeSpan).ShowMessage());
                }

                IsHolding = true;
                break;
            case HoldingState.Completed when IsHolding:
            case HoldingState.Canceled when IsHolding:
                if (MediaPlayer.PlaybackRate != _playbackRateBeforeHold)
                {
                    Messenger.Send(new ChangePlaybackRateRequestMessage(_playbackRateBeforeHold));
                    Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.RateDown, value: _playbackRateBeforeHold).ShowMessage());
                }

                IsHolding = false;
                break;
        }
    }

    private void ProcessPlayerGesture(PlaybackActionKind gestureOption, double change)
    {
        if (MediaPlayer is null) return;

        double playbackRate = MediaPlayer.PlaybackRate;
        double rateDelta = change / 20.0;

        switch (gestureOption)
        {
            case PlaybackActionKind.None:
                return;
            case PlaybackActionKind.PlayPause:
                Messenger.Send(new TogglePlayPauseMessage(true));
                break;
            case PlaybackActionKind.Rewind:
                if (MediaPlayer?.CanSeek ?? false)
                {
                    _timeBeforeManipulation = MediaPlayer.Position;
                    Messenger.Send(new TimeChangeOverrideMessage(true));
                    var newTime = Messenger.Send(new ChangeTimeRequestMessage(TimeSpan.FromSeconds(-_playerSettings.RewindStep), true)).Response.NewPosition;
                    UpdateTimeStatusMessage(newTime);
                }
                break;
            case PlaybackActionKind.FastForward:
                if (MediaPlayer?.CanSeek ?? false)
                {
                    _timeBeforeManipulation = MediaPlayer.Position;
                    Messenger.Send(new TimeChangeOverrideMessage(true));
                    var newTime = Messenger.Send(new ChangeTimeRequestMessage(TimeSpan.FromSeconds(_playerSettings.FastForwardStep), true)).Response.NewPosition;
                    UpdateTimeStatusMessage(newTime);
                }
                break;
            case PlaybackActionKind.DecreaseVolume:
                int volumeDown = Messenger.Send(new ChangeVolumeRequestMessage((int)-change, true));
                Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.Volume, value: volumeDown).ShowMessage());
                break;
            case PlaybackActionKind.IncreaseVolume:
                int volumeUp = Messenger.Send(new ChangeVolumeRequestMessage((int)change, true));
                Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.Volume, value: volumeUp).ShowMessage());
                break;
            case PlaybackActionKind.DecreaseRate:
                double rateDown = Messenger.Send(new ChangePlaybackRateRequestMessage(Math.Clamp(playbackRate - rateDelta, 0.25, 4)));
                Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.RateDown, value: rateDown).ShowMessage());
                break;
            case PlaybackActionKind.IncreaseRate:
                double rateUp = Messenger.Send(new ChangePlaybackRateRequestMessage(Math.Clamp(playbackRate + rateDelta, 0.25, 4)));
                Messenger.Send(new PlayerOsdUpdateMessage(PlaybackCommandKind.RateUp, value: rateUp).ShowMessage());
                break;
            case PlaybackActionKind.PreviousTrack:
                Messenger.Send(new TrackNavigationMessage(TrackNavigationDirection.Previous));
                break;
            case PlaybackActionKind.NextTrack:
                Messenger.Send(new TrackNavigationMessage(TrackNavigationDirection.Next));
                break;
            case PlaybackActionKind.PreviousChapter:
                MediaPlayer.PreviousChapter();
                break;
            case PlaybackActionKind.NextChapter:
                MediaPlayer.NextChapter();
                break;
        }
    }

    private void OnMediaFailed(IMediaPlayer sender, object? args)
    {
        _transportControlsService.ClosePlayback();
    }

    private void OnPositionChanged(IMediaPlayer sender, object? args)
    {
        _transportControlsService.UpdatePlaybackPosition(sender.Position, TimeSpan.Zero, sender.NaturalDuration);
    }

    private void OnPlaybackItemChanged(IMediaPlayer sender, ValueChangedEventArgs<IPlaybackItem?> args)
    {
        if (args.NewValue == null) ClearViewRequested?.Invoke(this, EventArgs.Empty);
    }

    private void TransportControlsOnPlaybackPositionChangeRequested(SystemMediaTransportControls sender, PlaybackPositionChangeRequestedEventArgs args)
    {
        if (MediaPlayer == null) return;
        MediaPlayer.Position = args.RequestedPlaybackPosition;
    }

    private void TransportControlsOnButtonPressed(SystemMediaTransportControls sender, SystemMediaTransportControlsButtonPressedEventArgs args)
    {
        if (MediaPlayer == null) return;
        switch (args.Button)
        {
            case SystemMediaTransportControlsButton.Pause:
                MediaPlayer.Pause();
                break;
            case SystemMediaTransportControlsButton.Play:
                MediaPlayer.Play();
                break;
            case SystemMediaTransportControlsButton.Stop:
                MediaPlayer.PlaybackItem = null;
                break;
            case SystemMediaTransportControlsButton.FastForward:
                MediaPlayer.Position += TimeSpan.FromSeconds(10);
                break;
            case SystemMediaTransportControlsButton.Rewind:
                MediaPlayer.Position -= TimeSpan.FromSeconds(10);
                break;
        }
    }

    private void OnPlaybackStateChanged(IMediaPlayer sender, object? args)
    {
        _dispatcherQueue.TryEnqueue(() =>
        {
            UpdateDisplayRequest(sender.PlaybackState, _requestTracker);
        });

        _transportControlsService.UpdatePlaybackStatus(sender.PlaybackState);
    }

    private void SetCropGeometry(Size size)
    {
        if (MediaPlayer == null || size.Width < 0 || size.Height < 0) return;
        Rect defaultSize = new(0, 0, 1, 1);
        if (size is { Width: 0, Height: 0 })
        {
            if (MediaPlayer.NormalizedSourceRect == defaultSize) return;
            MediaPlayer.NormalizedSourceRect = defaultSize;
        }
        else
        {
            if (double.IsNaN(size.Width) || double.IsNaN(size.Height))
            {
                size = _viewSize;
            }

            if (size.Width <= 0 || size.Height <= 0 ||
                MediaPlayer.NaturalVideoWidth == 0 || MediaPlayer.NaturalVideoHeight == 0)
            {
                return;
            }

            if (VideoTransformHelper.SwapsDimensions(VideoTransform))
            {
                size = new Size(size.Height, size.Width);
            }

            double leftOffset = 0.5, topOffset = 0.5;
            double widthRatio = size.Width / MediaPlayer.NaturalVideoWidth;
            double heightRatio = size.Height / MediaPlayer.NaturalVideoHeight;
            double ratio = Math.Max(widthRatio, heightRatio);
            double width = size.Width / ratio / MediaPlayer.NaturalVideoWidth;
            double height = size.Height / ratio / MediaPlayer.NaturalVideoHeight;
            leftOffset -= width / 2;
            topOffset -= height / 2;

            MediaPlayer.NormalizedSourceRect = new Rect(leftOffset, topOffset, width, height);
        }
    }

    private static void UpdateDisplayRequest(MediaPlaybackState state, DisplayRequestTracker tracker)
    {
        bool shouldActive = state
            is MediaPlaybackState.Playing
            or MediaPlaybackState.Buffering
            or MediaPlaybackState.Opening;
        if (shouldActive && !tracker.IsActive)
        {
            tracker.RequestActive();
        }
        else if (!shouldActive && tracker.IsActive)
        {
            tracker.RequestRelease();
        }
    }

    private void UpdateTimeStatusMessage(TimeSpan newTime)
    {
        TimeSpan delta = newTime - _timeBeforeManipulation;
        bool isDeltaPositive = delta.Ticks >= 0;

        var statusStrBuilder = new System.Text.StringBuilder(64);
        statusStrBuilder.Append(Humanizer.ToDuration(newTime))
            .Append(" (");

        if (isDeltaPositive)
            statusStrBuilder.Append('+');

        statusStrBuilder.Append(Humanizer.ToDuration(delta))
            .Append(')');

        Messenger.Send(
            new PlayerOsdUpdateMessage(
                isDeltaPositive ? PlaybackCommandKind.FastForward : PlaybackCommandKind.Rewind,
                value: statusStrBuilder.ToString())
            .ShowMessage());
    }
}
