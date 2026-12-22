using System;
using System.Threading.Tasks;
using CommunityToolkit.Mvvm.DependencyInjection;
using CommunityToolkit.Mvvm.Messaging;
using CommunityToolkit.WinUI;
using Screenbox.Core.Messages;
using Screenbox.Core.ViewModels;
using Screenbox.Dialogs;
using Windows.Foundation;
using Windows.Graphics.Display;
using Windows.System;
using Windows.UI.Input;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using Windows.UI.Xaml.Input;
using Windows.UI.Xaml.Media;

// The User Control item template is documented at https://go.microsoft.com/fwlink/?LinkId=234236

namespace Screenbox.Controls;

public sealed partial class PlayerElement : UserControl,
    IRecipient<LoginDialogRequestMessage>,
    IRecipient<QuestionDialogRequestMessage>
{
    public static readonly DependencyProperty ButtonMarginProperty = DependencyProperty.Register(
        nameof(ButtonMargin),
        typeof(Thickness),
        typeof(PlayerElement),
        new PropertyMetadata(default(Thickness)));

    public Thickness ButtonMargin
    {
        get => (Thickness)GetValue(ButtonMarginProperty);
        set => SetValue(ButtonMarginProperty, value);
    }

    private readonly DispatcherQueue _dispatcherQueue;
    private readonly GestureRecognizer _gestureRecognizer;
    private DisplayInformation? _displayInfo;
    private bool _shouldSuppressNextClick;
    private uint? _trackedPointerId;

    public event RoutedEventHandler? Click;

    internal PlayerElementViewModel ViewModel => (PlayerElementViewModel)DataContext;

    public PlayerElement()
    {
        this.InitializeComponent();
        _dispatcherQueue = DispatcherQueue.GetForCurrentThread();
        DataContext = Ioc.Default.GetRequiredService<PlayerElementViewModel>();

        _gestureRecognizer = new GestureRecognizer
        {
            GestureSettings = GestureSettings.Hold | GestureSettings.HoldWithMouse,
        };

        _gestureRecognizer.Holding += GestureRecognizer_OnHolding;

        try
        {
            _displayInfo = DisplayInformation.GetForCurrentView();
            _displayInfo.DpiChanged += DisplayInfo_OnDpiChanged;
        }
        catch (Exception)
        {
            _displayInfo = null;
        }

        WeakReferenceMessenger.Default.Register<LoginDialogRequestMessage>(this);
        WeakReferenceMessenger.Default.Register<QuestionDialogRequestMessage>(this);
    }

    private void OnUnloaded(object sender, RoutedEventArgs e)
    {
        WeakReferenceMessenger.Default.UnregisterAll(this);

        if (_displayInfo is not null)
        {
            _displayInfo.DpiChanged -= DisplayInfo_OnDpiChanged;
            _displayInfo = null;
        }

        if (_gestureRecognizer is not null)
        {
            _gestureRecognizer.CompleteGesture();
            _gestureRecognizer.GestureSettings = GestureSettings.None;
            _gestureRecognizer.Holding -= GestureRecognizer_OnHolding;
        }
    }

    private void DisplayInfo_OnDpiChanged(DisplayInformation sender, object args)
    {
        UpdateVideoHostTransform();
    }

    private void VideoHost_OnSizeChanged(object sender, SizeChangedEventArgs e)
    {
        UpdateVideoHostTransform();
        ViewModel.UpdatePlayerViewSize(e.NewSize);
    }

    private void UpdateVideoHostTransform()
    {
        if (VideoHost.ActualWidth <= 0 || VideoHost.ActualHeight <= 0)
        {
            return;
        }

        double dpiScale = 1.0;
        try
        {
            double rawScale = _displayInfo?.RawPixelsPerViewPixel ?? DisplayInformation.GetForCurrentView().RawPixelsPerViewPixel;
            if (double.IsFinite(rawScale) && rawScale > 0)
            {
                dpiScale = rawScale;
            }
        }
        catch (Exception)
        {
            dpiScale = 1.0;
        }

        // ISwapChainPanelNative2::SetSwapChainHandle does not support IDXGISwapChain2::SetMatrixTransform,
        // so counter-scale the SwapChainPanel by 1/DPI to prevent double-scaling (zoom/crop) while preserving
        // native 1:1 physical pixel sharpness for 1080p/4K HDR and Dolby Vision video.
        double physicalWidth = Math.Max(1.0, Math.Round(VideoHost.ActualWidth * dpiScale));
        double physicalHeight = Math.Max(1.0, Math.Round(VideoHost.ActualHeight * dpiScale));
        MfVideoView.Width = physicalWidth;
        MfVideoView.Height = physicalHeight;
        MfVideoView.RenderTransform = new ScaleTransform
        {
            ScaleX = 1.0 / dpiScale,
            ScaleY = 1.0 / dpiScale
        };
        VideoHost.Clip = new RectangleGeometry
        {
            Rect = new Rect(0, 0, VideoHost.ActualWidth, VideoHost.ActualHeight)
        };
    }

    private void MfVideoView_OnInitialized(object sender, VideoViewInitializedEventArgs e)
    {
        ViewModel.Initialize(e.SwapChainOptions);
    }

    private void MfVideoView_OnSurfaceChanged(object sender, VideoViewSurfaceChangedEventArgs e)
    {
        ViewModel.UpdateSurface(e.Width, e.Height, e.ScaleX, e.ScaleY);
    }

    private void MfVideoView_OnVideoTransformChanged(object sender, uint transform)
    {
        ViewModel.UpdateVideoTransform(transform);
    }

    private void VideoViewButton_OnTapped(object sender, TappedRoutedEventArgs e)
    {
        if (!IsEnabled) return;
        if (_shouldSuppressNextClick)
        {
            _shouldSuppressNextClick = false;
            return;
        }

        ViewModel.OnClick();
        Click?.Invoke(sender, e);
    }

    private void VideoViewButton_OnDoubleTapped(object sender, DoubleTappedRoutedEventArgs e)
    {
        if (!IsEnabled) return;
        ViewModel.OnClick();
        Click?.Invoke(sender, e);
    }

    private void VideoViewButton_OnPointerCanceled(object sender, PointerRoutedEventArgs e)
    {
        CompleteGestureRecognizerGesture();
        VideoViewButton.ReleasePointerCapture(e.Pointer);
        e.Handled = IsEnabled;
    }

    private void VideoViewButton_OnPointerMoved(object sender, PointerRoutedEventArgs e)
    {
        if (!IsEnabled || ViewModel.IsHolding || _trackedPointerId != e.Pointer.PointerId || !_gestureRecognizer.IsActive)
            return;

        try
        {
            _gestureRecognizer.ProcessMoveEvents(e.GetIntermediatePoints(this));
        }
        catch (Exception ex) when (ex is ArgumentException or System.Runtime.InteropServices.COMException)
        {
            CompleteGestureRecognizerGesture();
        }
    }

    private void VideoViewButton_OnPointerPressed(object sender, PointerRoutedEventArgs e)
    {
        if (!IsEnabled) return;

        if (_gestureRecognizer.IsActive)
            CompleteGestureRecognizerGesture();

        try
        {
            _gestureRecognizer.ProcessDownEvent(e.GetCurrentPoint(this));
        }
        catch (Exception ex) when (ex is ArgumentException or System.Runtime.InteropServices.COMException)
        {
            CompleteGestureRecognizerGesture();
            return;
        }

        _trackedPointerId = e.Pointer.PointerId;
        VideoViewButton.CapturePointer(e.Pointer);
        e.Handled = true;
    }

    private void VideoViewButton_OnPointerReleased(object sender, PointerRoutedEventArgs e)
    {
        if (IsEnabled && _trackedPointerId == e.Pointer.PointerId && _gestureRecognizer.IsActive)
        {
            try
            {
                _gestureRecognizer.ProcessUpEvent(e.GetCurrentPoint(this));
            }
            catch (Exception ex) when (ex is ArgumentException or System.Runtime.InteropServices.COMException)
            {
                CompleteGestureRecognizerGesture();
            }
        }

        if (_trackedPointerId == e.Pointer.PointerId)
        {
            _trackedPointerId = null;
        }

        VideoViewButton.ReleasePointerCapture(e.Pointer);
        e.Handled = IsEnabled;
    }

    private void VideoViewButton_OnPointerWheelChanged(object sender, PointerRoutedEventArgs e)
    {
        if (!IsEnabled) return;

        var pointer = e.GetCurrentPoint(VideoViewButton);
        var properties = pointer.Properties;
        ViewModel.ProcessPointerWheelInput(properties.MouseWheelDelta, properties.IsHorizontalMouseWheel);
        ViewModel.OnManipulationCompleted();
        e.Handled = true;
    }

    private void VideoViewButton_ManipulationDelta(object sender, ManipulationDeltaRoutedEventArgs e)
    {
        if (!IsEnabled) return;

        ViewModel.ProcessSlideGesture(e.Delta.Translation, e.Cumulative.Translation);
    }

    private void VideoViewButton_OnManipulationCompleted(object sender, ManipulationCompletedRoutedEventArgs e)
    {
        if (!IsEnabled) return;

        ViewModel.ProcessSwipeGesture(e.Cumulative.Translation);
        ViewModel.OnManipulationCompleted();
    }

    private void GestureRecognizer_OnHolding(GestureRecognizer sender, HoldingEventArgs args)
    {
        if (args.PointerDeviceType is not (Windows.Devices.Input.PointerDeviceType.Touch or Windows.Devices.Input.PointerDeviceType.Pen)
            && args.HoldingState is HoldingState.Completed or HoldingState.Canceled)
            _shouldSuppressNextClick = true;
        ViewModel.ProcessHoldingGesture(args.HoldingState);
    }

    private void CompleteGestureRecognizerGesture()
    {
        _trackedPointerId = null;
        _gestureRecognizer.CompleteGesture();
    }

    public void Receive(LoginDialogRequestMessage message)
    {
        message.Reply(_dispatcherQueue.EnqueueAsync(() =>
            VlcLoginDialog.GetCredentialsAsync(
                message.Title,
                message.Text,
                message.DefaultUsername,
                message.AskStoreCredential,
                message.CancellationToken)));
    }

    public void Receive(QuestionDialogRequestMessage message)
    {
        message.Reply(_dispatcherQueue.EnqueueAsync(() => ShowQuestionDialogAsync(message)));
    }

    private static async Task<QuestionDialogResult> ShowQuestionDialogAsync(QuestionDialogRequestMessage message)
    {
        message.CancellationToken.ThrowIfCancellationRequested();

        ContentDialog questionDialog = new()
        {
            Title = message.Title,
            Content = message.Text,
            CloseButtonText = message.CancelText,
            PrimaryButtonText = message.PrimaryActionText,
            SecondaryButtonText = message.SecondaryActionText,
            DefaultButton = ContentDialogButton.None
        };

        ContentDialogResult result = await questionDialog.ShowAsync().AsTask(message.CancellationToken);
        return result switch
        {
            ContentDialogResult.Primary => QuestionDialogResult.Primary,
            ContentDialogResult.Secondary => QuestionDialogResult.Secondary,
            _ => QuestionDialogResult.None
        };
    }
}
