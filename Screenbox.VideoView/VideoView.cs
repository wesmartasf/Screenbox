using System;
using System.Globalization;
using Windows.UI.Xaml;
using Windows.UI.Xaml.Controls;
using WinRT;

namespace Screenbox.Controls;

public sealed class VideoViewInitializedEventArgs : EventArgs
{
    public string[] SwapChainOptions { get; }

    public VideoViewInitializedEventArgs(string[] swapChainOptions) => SwapChainOptions = swapChainOptions;
}

public sealed class VideoViewSurfaceChangedEventArgs : EventArgs
{
    public uint Width { get; }
    public uint Height { get; }
    public float ScaleX { get; }
    public float ScaleY { get; }

    public VideoViewSurfaceChangedEventArgs(uint width, uint height, float scaleX, float scaleY)
    {
        Width = width;
        Height = height;
        ScaleX = scaleX;
        ScaleY = scaleY;
    }
}

/// <summary>
/// Hosts the XAML <see cref="SwapChainPanel"/> rendered natively by Windows Media Foundation
/// (<c>ID3D11VideoContext::VideoProcessorBlt</c> + <c>ISwapChainPanelNative</c>).
/// </summary>
public partial class VideoView : SwapChainPanel
{
    private const int MaxTextureDimension = 16384;
    private bool _initialized;

    public event EventHandler<VideoViewInitializedEventArgs>? Initialized;
    public event EventHandler<VideoViewSurfaceChangedEventArgs>? SurfaceChanged;
    public event EventHandler<uint>? VideoTransformChanged;

    public static readonly DependencyProperty VideoTransformProperty = DependencyProperty.Register(
        nameof(VideoTransform), typeof(uint), typeof(VideoView), new PropertyMetadata(0u, OnVideoTransformChanged));

    public uint VideoTransform
    {
        get => (uint)GetValue(VideoTransformProperty);
        set => SetValue(VideoTransformProperty, value);
    }

    public VideoView()
    {
        SizeChanged += (_, _) => HandleSurfaceUpdate();
        CompositionScaleChanged += (_, _) => HandleSurfaceUpdate();
        Unloaded += (_, _) => _initialized = false;
    }

    private void HandleSurfaceUpdate()
    {
        if (!double.IsFinite(ActualWidth) || !double.IsFinite(ActualHeight) ||
            ActualWidth <= 0 || ActualHeight <= 0 ||
            !double.IsFinite(CompositionScaleX) || !double.IsFinite(CompositionScaleY) ||
            CompositionScaleX <= 0 || CompositionScaleY <= 0)
        {
            return;
        }

        uint width = (uint)Math.Clamp(Math.Round(ActualWidth * CompositionScaleX), 1.0, MaxTextureDimension);
        uint height = (uint)Math.Clamp(Math.Round(ActualHeight * CompositionScaleY), 1.0, MaxTextureDimension);
        float scaleX = (float)CompositionScaleX;
        float scaleY = (float)CompositionScaleY;

        if (!_initialized)
        {
            nint panelPtr = 0;
            if (this is IWinRTObject winrtObj && winrtObj.NativeObject is not null)
            {
                panelPtr = winrtObj.NativeObject.ThisPtr;
            }

            if (panelPtr == 0)
            {
                return;
            }

            _initialized = true;
            string[] options =
            [
                $"--winrt-panel=0x{panelPtr:x}",
                $"--winrt-width={width}",
                $"--winrt-height={height}",
                $"--winrt-scale-x={scaleX.ToString(CultureInfo.InvariantCulture)}",
                $"--winrt-scale-y={scaleY.ToString(CultureInfo.InvariantCulture)}"
            ];
            Initialized?.Invoke(this, new VideoViewInitializedEventArgs(options));
        }
        else
        {
            SurfaceChanged?.Invoke(this, new VideoViewSurfaceChangedEventArgs(width, height, scaleX, scaleY));
        }
    }

    private static void OnVideoTransformChanged(DependencyObject d, DependencyPropertyChangedEventArgs e)
    {
        if (d is VideoView videoView)
        {
            videoView.VideoTransformChanged?.Invoke(videoView, videoView.VideoTransform);
        }
    }
}
