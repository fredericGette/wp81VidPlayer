# wp81vidplayer

Windows Phone 8.1 application playing a raw H.264 video stream received over TCP, e.g. the camera of another Lumia running [wp81VidCam](https://github.com/fredericGette/wp81VidCam), with the lowest latency. The video is decoded by the hardware of the phone.

It behaves like:
```
ffplay -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 -framedrop -vf setpts=0 -f h264 tcp://<server>:5000
```
The video path comes from [wp81DxVidPlayer](https://github.com/fredericGette/wp81DxVidPlayer) (LLVM, DirectX only); this application keeps a XAML interface: address of the server, full screen, rotation.

## Usage

On the server (the phone filming):
```
wp81vidcam.exe -p 5000
```
On the phone running wp81vidplayer: enter the IP address of the server and the port (5000), then press **Connect**. Both devices must be on the same network (Wi-Fi).

- Tap the video, or the **Full screen** button, to hide the controls and the status bar. Rotate the phone for landscape. The hardware Back button leaves full screen.
- The status lines show the resolution, the frames displayed per second, the bitrate, the frames dropped, and the delays of the player:
  ```
  1280x720 - 30 fps - 2900 kbit/s - 0 dropped
  decode 3 ms - to screen 12 ms (max 25)
  ```
  `dropped`: frames decoded but replaced by a newer one before the next screen refresh. `decode`: from the reception of the complete frame to its output by the decoder. `to screen`: from the reception of the complete frame to its drawing, presented at the next refresh (<= 16.7 ms later).
- **Disconnect** closes the connection. wp81vidcam then stops (one client per run): restart it before connecting again.
- The screen stays on while a stream is playing. The connection is closed when the application is suspended.

Any server sending an H.264 elementary stream (Annex-B, with SPS/PPS before the keyframes) to a client that sends nothing works too, e.g. from a PC:
```
ffmpeg -re -i video.mp4 -an -c:v libx264 -profile:v main -bf 0 -g 30 -f h264 tcp://0.0.0.0:5000?listen
```
The HTTP / MPEG-TS mode of wp81vidcam (for VLC) isn't supported: the application doesn't send an HTTP request, so wp81vidcam selects the raw H.264 stream.

## How it works

| ffplay option | wp81vidplayer |
|---|---|
| `-probesize 32 -analyzeduration 0` | no analysis of the stream: the frames before the first keyframe with an SPS are dropped, and the size of the video is read from that SPS |
| `-fflags nobuffer` | each frame goes to the decoder as soon as it's complete, and is taken out of the decoder at once: no queue between the socket, the decoder and the screen |
| `-flags low_delay` | low-latency mode of the decoder (`CODECAPI_AVLowLatencyMode`): one frame out for each frame in |
| `-vf setpts=0` | no timestamps, no pacing: the newest decoded frame is displayed at the next screen refresh |
| `-framedrop` | one-frame mailbox between the decoder and the screen: a frame not yet displayed when the next one is decoded is dropped |

- `StreamPlayer.cpp`: a `StreamSocket` (`NoDelay`) connects to the server and reads the stream; the bytes go to the parser, and each complete frame is decoded at once, on the thread of the read loop.
- `H264Parser.cpp`: splits the Annex-B stream into NAL units (start codes), groups them into access units (one per frame), and decodes the picture size from the SPS. A frame is complete as soon as the header of a NAL unit starting the next access unit (delimiter, SPS, PPS, SEI) arrives: wp81vidcam sends the access unit delimiter of the next frame right after each frame, so the frame is decoded as soon as its last byte arrives (ffplay waits for the next frame, 1/30 s later).
- `H264Decoder.cpp`: the **Microsoft H264 Video Decoder MFT** (`msmpeg2vdec.dll`), driven synchronously (`ProcessInput` / `ProcessOutput`). It's given a DXGI device manager (`MFT_MESSAGE_SET_D3D_MANAGER`) on the Direct3D 11 device of the application, so it decodes with DXVA (the video hardware of the Snapdragon, about 2-3 ms per 720p frame on a Lumia 520). The decoded frames stay in video memory. In an AppContainer `CoCreateInstance` of the decoder fails (`REGDB_E_CLASSNOTREG`): its class factory is taken from `msmpeg2vdec.dll` with `LoadLibraryExW` + `DllGetClassObject`.
- `VideoConverter.cpp`: the decoder only outputs `420O` surfaces (`DXGI_FORMAT_420_OPAQUE`), readable only by the D3D11 video processor: `VideoProcessorBlt` converts them to a BGRA texture (BT.601 studio range -> full range RGB).
- `VideoEngine.cpp`: the device (`D3D11_CREATE_DEVICE_VIDEO_SUPPORT`, multithread protected), the decoder, the one-frame mailbox and a render thread. Woken by each decoded frame, the render thread takes the newest one, converts it, draws it with Direct2D (scaled to fit, black bars) in the swap chain of the `SwapChainPanel` of the page, and presents it at the next vsync (`Present(1, 0)`, outside of the device lock). The device lock is never held while calling the decoder: it uses the device from its own threads too (deadlock in `SetOutputType` otherwise).
- Wi-Fi power saving: an access point holds the packets for a phone whose Wi-Fi sleeps, and delivers them in bursts (gaps of 100 to 300 ms). While connected, the application sends a 1-byte UDP datagram to the server every 20 ms (discard port 9, nothing answers), to keep the Wi-Fi of the phone awake (`gap` and `ka` sent/failed in the debug output, `KEEP_AWAKE_PERIOD` in `StreamPlayer.cpp`, 0 disables it). Without it, the video displays the bursts as freezes followed by a jump: the player doesn't buffer.
- The statistics of each second are in the debug output (`in` frames received, `skip` before the first keyframe, `dec` decoded, `shown`, `drop`, the delays avg/max, the longest `gap` between two frames).

The previous version played the stream with a `MediaElement` (`MediaStreamSource`, timestamps on its presentation clock and a jitter buffer of 30-80 ms): smoother on an irregular network, but later.

## Deployment

Deploy the .appx with the _Windows Phone Application Deployment_ tool installed along Visual Studio, or [CMD.Injector](https://github.com/fadilfadz01/CMD.Injector_WP8). The application only uses public APIs: no root or driver needed.

## Building

Compilation requires Visual Studio 2015 with the Windows Phone 8.1 tools (toolset `v120_wp81`).

Open `wp81vidplayer.sln`, select **Release | ARM**, then **Project > Store > Create App Packages...** (the package is a plain `.appx`, `AppxBundle=Never`). Or deploy directly to a developer-unlocked phone connected over USB (**Device**).
