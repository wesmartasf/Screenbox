using System;
using System.Globalization;
using Microsoft.Extensions.Logging;
using Screenbox.Core.MediaSources;
using Screenbox.Core.Playback;

namespace Screenbox.Core.Services;

/// <summary>
/// Manages lifecycle of native Windows Media Foundation + ISpatialAudioClient playback instances.
/// No fallback playback engine is configured.
/// </summary>
public sealed class PlayerService : IPlayerService
{
    private readonly ILogger<PlayerService> _logger;
    private readonly ILogger<MfMediaPlayer> _playerLogger;

    public PlayerService(
        ILogger<PlayerService> logger,
        ILogger<MfMediaPlayer> playerLogger)
    {
        _logger = logger;
        _playerLogger = playerLogger;
    }

    public IMediaPlayer Initialize(string[] swapChainOptions)
    {
        MfMediaPlayer mediaPlayer = new(_playerLogger);

        nint panelPtr = 0;
        uint width = 1280;
        uint height = 720;
        float scaleX = 1.0f;
        float scaleY = 1.0f;

        foreach (string option in swapChainOptions)
        {
            if (option.StartsWith("--winrt-panel=0x", StringComparison.OrdinalIgnoreCase) &&
                long.TryParse(option.AsSpan(16), NumberStyles.HexNumber, CultureInfo.InvariantCulture, out long ptrVal))
            {
                panelPtr = (nint)ptrVal;
            }
            else if (option.StartsWith("--winrt-width=", StringComparison.OrdinalIgnoreCase) &&
                     uint.TryParse(option.AsSpan(14), NumberStyles.Integer, CultureInfo.InvariantCulture, out uint w))
            {
                width = w;
            }
            else if (option.StartsWith("--winrt-height=", StringComparison.OrdinalIgnoreCase) &&
                     uint.TryParse(option.AsSpan(15), NumberStyles.Integer, CultureInfo.InvariantCulture, out uint h))
            {
                height = h;
            }
            else if (option.StartsWith("--winrt-scale-x=", StringComparison.OrdinalIgnoreCase) &&
                     float.TryParse(option.AsSpan(16), NumberStyles.Float, CultureInfo.InvariantCulture, out float sx))
            {
                scaleX = sx;
            }
            else if (option.StartsWith("--winrt-scale-y=", StringComparison.OrdinalIgnoreCase) &&
                     float.TryParse(option.AsSpan(16), NumberStyles.Float, CultureInfo.InvariantCulture, out float sy))
            {
                scaleY = sy;
            }
        }

        if (panelPtr != 0)
        {
            mediaPlayer.AttachSwapChainPanel(panelPtr, width, height, scaleX, scaleY);
        }

        _logger.LogInformation("Initialized native Windows Media Foundation + ISpatialAudioClient player.");
        return mediaPlayer;
    }

    public IPlaybackItem CreatePlaybackItem(IMediaPlayer player, IMediaSource source, params string[] options)
    {
        if (player is not MfMediaPlayer)
        {
            throw new NotSupportedException("Only MfMediaPlayer is supported.");
        }

        return new MfPlaybackItem(source);
    }

    public void DisposePlayer(IMediaPlayer player)
    {
        if (player is MfMediaPlayer mfMediaPlayer)
        {
            mfMediaPlayer.Dispose();
        }
    }
}
