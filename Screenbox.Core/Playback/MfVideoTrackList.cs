using System.Collections.Generic;
using Windows.Media.Core;

namespace Screenbox.Core.Playback;

public sealed partial class MfVideoTrackList : SingleSelectTrackList<VideoTrack>
{
    internal MfMediaPlayer? Player { get; set; }

    public MfVideoTrackList()
    {
        SelectedIndexChanged += OnSelectedIndexChanged;
    }

    internal void Populate(IEnumerable<VideoTrack> tracks, int selectedIndex = 0)
    {
        TrackList.Clear();
        TrackList.AddRange(tracks);
        SelectedIndex = TrackList.Count > 0 ? (selectedIndex >= 0 && selectedIndex < TrackList.Count ? selectedIndex : 0) : -1;
    }

    internal void Detach()
    {
        Player = null;
    }

    private void OnSelectedIndexChanged(ISingleSelectMediaTrackList sender, object? args)
    {
        if (Player is null) return;
        if (SelectedIndex >= 0 && SelectedIndex < TrackList.Count &&
            int.TryParse(TrackList[SelectedIndex].Id, out int streamIndex))
        {
            Player.SelectNativeStream(MediaFoundationInterop.TrackVideo, streamIndex);
        }
        else if (SelectedIndex < 0)
        {
            Player.SelectNativeStream(MediaFoundationInterop.TrackVideo, -1);
        }
    }
}
