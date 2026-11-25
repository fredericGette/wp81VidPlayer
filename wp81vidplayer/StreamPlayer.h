//
// StreamPlayer.h
// TCP client receiving a raw H.264 stream (wp81vidcam -p <port>) and feeding a MediaStreamSource
// that a MediaElement plays with the hardware decoder of the phone.
//

#pragma once

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include "H264Parser.h"

namespace wp81vidplayer
{
	void Debug(const char * format, ...); // MainPage.xaml.cpp

	class StreamPlayer : public std::enable_shared_from_this<StreamPlayer>
	{
	public:
		struct Stats
		{
			uint64_t bytesReceived;
			uint32_t framesReceived;	// access units received
			uint32_t framesDelivered;	// samples given to the MediaElement
			uint32_t framesDropped;		// waiting for a keyframe, or late
			int width;
			int height;
			int64_t lastTimestamp;		// of the last sample, 100-ns units
			uint32_t queued;			// frames waiting for a sample request
			bool requestPending;		// the MediaElement waits for a frame
		};

		// The callbacks are called on a thread pool thread: marshal them to the UI thread.
		// ready: the MediaStreamSource to give to MediaElement::SetMediaStreamSource (once, at the first keyframe)
		// stopped: the connection ended (error or server gone), not called after Stop()
		typedef std::function<void(Windows::Media::Core::MediaStreamSource^ source, int width, int height)> ReadyCallback;
		typedef std::function<void(Platform::String^ reason)> StoppedCallback;

		StreamPlayer(ReadyCallback ready, StoppedCallback stopped);
		~StreamPlayer();

		// Connects to the server and starts receiving. Call once.
		void Start(Platform::String^ host, Platform::String^ port);
		// Closes the connection and ends the media stream.
		void Stop();

		// Synchronizes the timestamps of the samples with the presentation clock of the MediaElement:
		// call it with MediaElement::Position when it starts playing, and then periodically.
		void SyncClock(Windows::Foundation::TimeSpan position);

		Stats GetStats();

	private:
		void ReadLoop();
		void OnAccessUnit(H264AccessUnit &au);
		void Shutdown(Platform::String^ reason, bool notify);
		void OnSampleRequested(Windows::Media::Core::MediaStreamSource^ sender,
			Windows::Media::Core::MediaStreamSourceSampleRequestedEventArgs^ args);
		Windows::Media::Core::MediaStreamSample^ MakeSample(H264AccessUnit &au);
		Windows::Media::Core::MediaStreamSource^ CreateSource(int width, int height);
		static int64_t Now(); // 100-ns units

		ReadyCallback _ready;
		StoppedCallback _stopped;

		Windows::Networking::Sockets::StreamSocket^ _socket;
		Windows::Storage::Streams::DataReader^ _reader;
		Windows::Media::Core::MediaStreamSource^ _source;
		H264Parser _parser;		// used only by the read loop

		std::mutex _lock;		// protects the members below
		bool _isStopped;
		std::deque<H264AccessUnit> _queue;
		Windows::Media::Core::MediaStreamSourceSampleRequest^ _pendingRequest;
		Windows::Media::Core::MediaStreamSourceSampleRequestDeferral^ _pendingDeferral;
		bool _waitKeyframe;

		// Timestamps: before the MediaElement plays, 1 ms apart; then base + elapsed time
		bool _clockSynced;
		int64_t _clockBaseTs;	// timestamp at _clockBaseQpc
		int64_t _clockBaseQpc;	// Now() when the clock was synchronized
		int64_t _lastTs;		// timestamp of the last sample (strictly increasing)

		Stats _stats;
	};
}
