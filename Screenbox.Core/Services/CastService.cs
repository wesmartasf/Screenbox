using Screenbox.Core.Helpers;
using Screenbox.Core.Models;
using Screenbox.Core.Playback;

namespace Screenbox.Core.Services;

/// <summary>
/// Cast service placeholder after removing LibVLC Chromecast renderer discovery.
/// Native Windows Media Foundation playback does not bundle LibVLC cast renderers.
/// </summary>
public sealed class CastService : ICastService
{
    public RendererWatcher CreateRendererWatcher(IMediaPlayer player)
    {
        return new RendererWatcher();
    }

    public bool SetActiveRenderer(IMediaPlayer player, Renderer? renderer)
    {
        return false;
    }
}
