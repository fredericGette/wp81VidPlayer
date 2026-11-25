# wp81vidplayer

Windows Phone 8.1 application playing a raw H.264 video stream received over TCP, e.g. the camera of another Lumia running [wp81vidcam](https://github.com/fredericGette/wp81vidcam).

## Usage

On the server (the phone filming):
```
wp81vidcam.exe -p 5000
```
On the phone running wp81vidplayer: enter the IP address of the server and the port (5000), then press **Connect**. Both devices must be on the same network (Wi-Fi).

- Tap the video, or the **Full screen** button, to hide the controls and the status bar. Rotate the phone for landscape. The hardware Back button leaves full screen.
- The status line shows the resolution, the frame rate, the bitrate and the number of dropped frames.
- **Disconnect** closes the connection. wp81vidcam then stops (one client per run): restart it before connecting again.
- The screen stays on while a stream is playing. The connection is closed when the application is suspended.

Any server sending an H.264 elementary stream (Annex-B, with SPS/PPS before the keyframes) to a client that sends nothing works too, e.g. from a PC:
```
ffmpeg -re -i video.mp4 -an -c:v libx264 -profile:v main -bf 0 -g 30 -f h264 tcp://0.0.0.0:5000?listen
```
The HTTP / MPEG-TS mode of wp81vidcam (for VLC) isn't supported: the application doesn't send an HTTP request, so wp81vidcam selects the raw H.264 stream.

## How it works

- `StreamPlayer.cpp`: a `StreamSocket` connects to the server and reads the stream; the bytes go to the parser. The frames feed a `Windows.Media.Core.MediaStreamSource` (`VideoEncodingProperties::CreateH264()`, size from the SPS, `BufferTime` 0), played by a `MediaElement` (`RealTimePlayback`) with the hardware decoder of the phone.
- `H264Parser.cpp`: splits the Annex-B stream into NAL units (start codes), groups them into access units (one per frame: access unit delimiter, or first slice of a picture), and decodes the picture size from the SPS.
- A raw H.264 stream has no timestamps. Each frame is timestamped when it's given to the `MediaElement`, on its presentation clock (`MediaElement.Position`, plus 40 ms): the frames are displayed as soon as they arrive, at the pace of the server, whatever its frame rate. The frames received before the first keyframe are dropped; when the `MediaElement` falls more than 15 frames behind, the old frames are dropped up to the last keyframe.

## Deployment

Deploy the .appx with the _Windows Phone Application Deployment_ tool installed along Visual Studio, or [CMD.Injector](https://github.com/fadilfadz01/CMD.Injector_WP8). The application only uses public APIs: no root or driver needed.

## Building

Compilation requires Visual Studio 2015 with the Windows Phone 8.1 tools (toolset `v120_wp81`).

Open `wp81vidplayer.sln`, select **Release | ARM**, then **Project > Store > Create App Packages...** (the package is a plain `.appx`, `AppxBundle=Never`). Or deploy directly to a developer-unlocked phone connected over USB (**Device**).
