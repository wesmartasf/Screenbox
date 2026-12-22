namespace Screenbox.Core.Models;

/// <summary>
/// Engine-neutral representation of a network cast renderer.
/// </summary>
public sealed partial class Renderer
{
    public bool IsAvailable { get; private set; }

    public string Name { get; }

    public string Type { get; }

    public string? IconUri { get; }

    public bool CanRenderVideo { get; }

    public bool CanRenderAudio { get; }

    public Renderer(string name, string type, string? iconUri = null, bool canRenderVideo = false, bool canRenderAudio = false)
    {
        Name = name;
        Type = type;
        IconUri = iconUri;
        CanRenderVideo = canRenderVideo;
        CanRenderAudio = canRenderAudio;
        IsAvailable = true;
    }

    internal void Dispose()
    {
        IsAvailable = false;
    }

    public override string ToString()
    {
        return $"{Name}, {Type}";
    }
}
