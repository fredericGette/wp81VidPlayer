//
// StreamPlayer.cpp
// StreamSocket -> H264Parser -> VideoEngine (hardware decoder -> newest frame on the screen).
//

#include "pch.h"
#include "StreamPlayer.h"

using namespace wp81vidplayer;

using namespace Platform;
using namespace Windows::Foundation;
using namespace Windows::Networking;
using namespace Windows::Networking::Sockets;
using namespace Windows::Storage::Streams;
using namespace Windows::System::Threading;
using namespace concurrency;

namespace
{
	const unsigned int READ_SIZE = 65536;
	// Keep-awake datagrams: 1 byte to the discard port of the server, every 20 ms (0 disables them). Sending keeps
	// the Wi-Fi of the phone awake: the frames arrive as they're sent instead of in bursts.
	const int64_t KEEP_AWAKE_PERIOD = 200000;	// 100-ns units
	const wchar_t *KEEP_AWAKE_PORT = L"9";		// discard: nothing answers, wp81vidcam doesn't listen to UDP
}

StreamPlayer::StreamPlayer(std::shared_ptr<VideoEngine> engine, StoppedCallback stopped) :
	_engine(engine),
	_stream(engine->StartStream()),
	_stopped(stopped),
	_parser([this](H264AccessUnit &au) { OnAccessUnit(au); }),
	_isStopped(false),
	_lastArrival(0),
	_maxGap(0),
	_keepAwakePending(false)
{
	memset(&_stats, 0, sizeof(_stats));
}

StreamPlayer::~StreamPlayer()
{
	Shutdown(nullptr, false);
}

int64_t StreamPlayer::Now()
{
	static LARGE_INTEGER frequency = { 0 };
	if (frequency.QuadPart == 0) QueryPerformanceFrequency(&frequency);
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	int64_t seconds = counter.QuadPart / frequency.QuadPart;
	int64_t rest = counter.QuadPart % frequency.QuadPart;
	return seconds * 10000000LL + (rest * 10000000LL) / frequency.QuadPart;
}

void StreamPlayer::Start(String^ host, String^ port)
{
	auto self = shared_from_this();
	try
	{
		HostName^ hostName = ref new HostName(host);
		StreamSocket^ socket = ref new StreamSocket();
		socket->Control->NoDelay = true;
		{
			std::lock_guard<std::mutex> guard(_lock);
			_socket = socket;
		}

		// wp81vidcam sends raw H.264 to a client that sends nothing: just connect and read.
		create_task(socket->ConnectAsync(hostName, port)).then([self, socket, hostName]()
		{
			{
				std::lock_guard<std::mutex> guard(self->_lock);
				if (self->_isStopped) return;
			}
			Debug("Connected\n");
			self->StartKeepAwake(hostName);
			self->_reader = ref new DataReader(socket->InputStream);
			self->_reader->InputStreamOptions = InputStreamOptions::Partial;
			self->ReadLoop();
		}, task_continuation_context::use_arbitrary()).then([self](task<void> t)
		{
			try
			{
				t.get();
			}
			catch (Exception^ e)
			{
				self->Shutdown(ref new String(L"Connection failed: ") + e->Message, true);
			}
			catch (const task_canceled &)
			{
				self->Shutdown("Connection canceled", true);
			}
		}, task_continuation_context::use_arbitrary());
	}
	catch (Exception^ e)
	{
		Shutdown(ref new String(L"Invalid server: ") + e->Message, true);
	}
}

void StreamPlayer::ReadLoop()
{
	auto self = shared_from_this();
	create_task(_reader->LoadAsync(READ_SIZE)).then([self](unsigned int count) -> bool
	{
		{
			std::lock_guard<std::mutex> guard(self->_lock);
			if (self->_isStopped) return false;
			self->_stats.bytesReceived += count;
		}
		if (count == 0)
		{
			self->Shutdown("The server closed the connection", true);
			return false;
		}
		std::vector<uint8_t> data(count);
		self->_reader->ReadBytes(ArrayReference<unsigned char>(data.data(), count));
		self->_parser.Push(data.data(), data.size()); // calls OnAccessUnit for each complete frame
		return true;
	}, task_continuation_context::use_arbitrary()).then([self](task<bool> t)
	{
		try
		{
			if (t.get()) self->ReadLoop();
		}
		catch (Exception^ e)
		{
			self->Shutdown(ref new String(L"Connection lost: ") + e->Message, true);
		}
		catch (const task_canceled &)
		{
			self->Shutdown("Connection canceled", true);
		}
	}, task_continuation_context::use_arbitrary());
}

// Read loop: one complete frame. Decoded at once ("-fflags nobuffer"), on this thread.
void StreamPlayer::OnAccessUnit(H264AccessUnit &au)
{
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped) return;
		_stats.framesReceived++;
		_stats.width = _parser.Width();
		_stats.height = _parser.Height();

		// Irregularity of the stream (Wi-Fi power saving: see the keep-awake datagrams)
		int64_t now = Now();
		if (_lastArrival != 0 && now - _lastArrival > _maxGap) _maxGap = now - _lastArrival;
		_lastArrival = now;
	}
	_engine->Decode(_stream, au, _parser.Width(), _parser.Height());
}

void StreamPlayer::StartKeepAwake(HostName^ host)
{
	if (KEEP_AWAKE_PERIOD <= 0) return;
	auto self = shared_from_this();
	DatagramSocket^ socket = ref new DatagramSocket();
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped) return;
		_keepAwakeSocket = socket;
	}
	// Unconnected output stream: an ICMP "port unreachable" from the server doesn't make the next sends fail
	create_task(socket->GetOutputStreamAsync(host, ref new String(KEEP_AWAKE_PORT))).then([self](IOutputStream^ stream)
	{
		DataWriter^ writer = ref new DataWriter(stream);
		std::weak_ptr<StreamPlayer> weak = self;
		TimeSpan period;
		period.Duration = KEEP_AWAKE_PERIOD;
		ThreadPoolTimer^ timer = ThreadPoolTimer::CreatePeriodicTimer(ref new TimerElapsedHandler([weak](ThreadPoolTimer^)
		{
			auto player = weak.lock();
			if (player) player->SendKeepAwake();
		}), period);
		std::lock_guard<std::mutex> guard(self->_lock);
		if (self->_isStopped)
		{
			timer->Cancel();
			return;
		}
		self->_keepAwakeWriter = writer;
		self->_keepAwakeTimer = timer;
		Debug("Keep-awake datagrams every %d ms\n", (int)(KEEP_AWAKE_PERIOD / 10000));
	}, task_continuation_context::use_arbitrary()).then([](task<void> t)
	{
		try
		{
			t.get();
		}
		catch (Exception^ e)
		{
			// Not fatal: the video plays, maybe with more jitter
			Debug("Keep-awake not started: 0x%08X\n", (unsigned int)e->HResult);
		}
	}, task_continuation_context::use_arbitrary());
}

// Timer thread
void StreamPlayer::SendKeepAwake()
{
	DataWriter^ writer = nullptr;
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped || _keepAwakePending || _keepAwakeWriter == nullptr) return;
		_keepAwakePending = true;
		writer = _keepAwakeWriter;
	}
	auto self = shared_from_this();
	try
	{
		writer->WriteByte(0);
		create_task(writer->StoreAsync()).then([self](task<unsigned int> t)
		{
			bool ok = false;
			try
			{
				t.get();
				ok = true;
			}
			catch (Exception^)
			{
			}
			std::lock_guard<std::mutex> guard(self->_lock);
			self->_keepAwakePending = false;
			if (ok) self->_stats.keepAwakeSent++;
			else self->_stats.keepAwakeFailed++;
		}, task_continuation_context::use_arbitrary());
	}
	catch (Exception^)
	{
		std::lock_guard<std::mutex> guard(_lock);
		_keepAwakePending = false;
		_stats.keepAwakeFailed++;
	}
}

StreamPlayer::Stats StreamPlayer::GetStats()
{
	std::lock_guard<std::mutex> guard(_lock);
	Stats stats = _stats;
	stats.maxGap = _maxGap;
	_maxGap = 0;
	return stats;
}

void StreamPlayer::Stop()
{
	Shutdown(nullptr, false);
}

void StreamPlayer::Shutdown(String^ reason, bool notify)
{
	StreamSocket^ socket = nullptr;
	DatagramSocket^ keepAwakeSocket = nullptr;
	ThreadPoolTimer^ keepAwakeTimer = nullptr;
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped) return;
		_isStopped = true;
		socket = _socket;
		_socket = nullptr;
		keepAwakeSocket = _keepAwakeSocket;
		keepAwakeTimer = _keepAwakeTimer;
		_keepAwakeSocket = nullptr;
		_keepAwakeTimer = nullptr;
		_keepAwakeWriter = nullptr;
	}

	if (socket != nullptr)
	{
		delete socket; // Close(): ends a pending ConnectAsync/LoadAsync
	}
	if (keepAwakeTimer != nullptr)
	{
		keepAwakeTimer->Cancel();
	}
	if (keepAwakeSocket != nullptr)
	{
		delete keepAwakeSocket; // Close()
	}
	if (notify && _stopped)
	{
		_stopped(reason);
	}
}
