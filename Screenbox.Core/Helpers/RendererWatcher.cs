using System;
using System.Collections.Generic;
using Screenbox.Core.Events;
using Screenbox.Core.Models;

namespace Screenbox.Core.Helpers;

/// <summary>
/// Engine-neutral renderer watcher (no-op when LibVLC Chromecast discovery is removed).
/// </summary>
public sealed partial class RendererWatcher : IDisposable
{
    public event EventHandler<RendererFoundEventArgs>? RendererFound
    {
        add { }
        remove { }
    }

    public event EventHandler<RendererLostEventArgs>? RendererLost
    {
        add { }
        remove { }
    }

    public bool IsStarted { get; private set; }

    private readonly List<Renderer> _renderers = [];

    internal RendererWatcher()
    {
    }

    public IReadOnlyList<Renderer> GetRenderers()
    {
        return _renderers.AsReadOnly();
    }

    public bool Start()
    {
        IsStarted = true;
        return false;
    }

    public void Stop()
    {
        IsStarted = false;
        _renderers.Clear();
    }

    public void Dispose()
    {
        Stop();
    }
}
