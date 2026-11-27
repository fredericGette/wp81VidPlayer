//
// StreamPlayer.h
// TCP client receiving a raw H.264 stream (wp81vidcam -p <port>): each complete access unit is given at once to the
// VideoEngine, which decodes it with the hardware decoder and displays the newest frame (like ffplay, low latency).
//

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include "H264Parser.h"
#include "VideoEngine.h"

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
			int width;					// from the last SPS
			int height;
			int64_t maxGap;				// longest interval between two frames since the last GetStats, 100-ns units
			uint32_t keepAwakeSent;		// keep-awake datagrams sent
			uint32_t keepAwakeFailed;	// keep-awake datagrams that couldn't be sent
		};

		// Called on a thread pool thread: marshal it to the UI thread.
		// stopped: the connection ended (error or server gone), not called after Stop()
		typedef std::function<void(Platform::String^ reason)> StoppedCallback;

		StreamPlayer(std::shared_ptr<VideoEngine> engine, StoppedCallback stopped);
		~StreamPlayer();

		// Connects to the server and starts receiving. Call once.
		void Start(Platform::String^ host, Platform::String^ port);
		// Closes the connection.
		void Stop();

		Stats GetStats();

	private:
		void ReadLoop();
		void OnAccessUnit(H264AccessUnit &au);
		void Shutdown(Platform::String^ reason, bool notify);
		void StartKeepAwake(Windows::Networking::HostName^ host);
		void SendKeepAwake();
		static int64_t Now(); // 100-ns units

		std::shared_ptr<VideoEngine> _engine;
		unsigned int _stream;	// id of the stream in the engine
		StoppedCallback _stopped;

		Windows::Networking::Sockets::StreamSocket^ _socket;
		Windows::Storage::Streams::DataReader^ _reader;
		H264Parser _parser;		// used only by the read loop

		std::mutex _lock;		// protects the members below
		bool _isStopped;
		int64_t _lastArrival;	// Now() when the last access unit arrived, 0 before the first
		int64_t _maxGap;		// longest interval between two access units since the last GetStats

		// Keep-awake: small UDP datagrams sent to the server, so that the Wi-Fi of the phone stays out of
		// power saving (the access point holds the frames for a sleeping phone, and delivers them in bursts)
		Windows::Networking::Sockets::DatagramSocket^ _keepAwakeSocket;
		Windows::Storage::Streams::DataWriter^ _keepAwakeWriter;
		Windows::System::Threading::ThreadPoolTimer^ _keepAwakeTimer;
		bool _keepAwakePending;	// a datagram is being sent

		Stats _stats;
	};
}
