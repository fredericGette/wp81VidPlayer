//
// StreamPlayer.cpp
// StreamSocket -> H264Parser -> queue of access units -> MediaStreamSource samples.
//

#include "pch.h"
#include "StreamPlayer.h"

using namespace wp81vidplayer;

using namespace Platform;
using namespace Windows::Foundation;
using namespace Windows::Media::Core;
using namespace Windows::Media::MediaProperties;
using namespace Windows::Networking;
using namespace Windows::Networking::Sockets;
using namespace Windows::Storage::Streams;
using namespace concurrency;

namespace
{
	const unsigned int READ_SIZE = 65536;
	// Frames waiting for the MediaElement before the oldest ones are dropped (0.5 s at 30 fps)
	const size_t MAX_QUEUE = 15;
	// Timestamps in 100-ns units
	const int64_t TS_STEP = 10000;				// 1 ms: minimum interval between two samples
	const int64_t TS_LEAD = 400000;				// 40 ms ahead of the presentation clock, so that no frame is late
	const int64_t TS_RESYNC = 1500000;			// resynchronize when the clock drifts by more than 150 ms
	const uint32_t AUTO_SYNC_SAMPLES = 90;		// fallback when SyncClock is never called
}

StreamPlayer::StreamPlayer(ReadyCallback ready, StoppedCallback stopped) :
	_ready(ready),
	_stopped(stopped),
	_parser([this](H264AccessUnit &au) { OnAccessUnit(au); }),
	_isStopped(false),
	_waitKeyframe(true),
	_clockSynced(false),
	_clockBaseTs(0),
	_clockBaseQpc(0),
	_lastTs(0)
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
		create_task(socket->ConnectAsync(hostName, port)).then([self, socket]()
		{
			{
				std::lock_guard<std::mutex> guard(self->_lock);
				if (self->_isStopped) return;
			}
			Debug("Connected\n");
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

void StreamPlayer::OnAccessUnit(H264AccessUnit &au)
{
	MediaStreamSource^ newSource = nullptr;
	MediaStreamSourceSampleRequest^ request = nullptr;
	MediaStreamSourceSampleRequestDeferral^ deferral = nullptr;
	MediaStreamSample^ sample = nullptr;
	int width, height;
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped) return;
		_stats.framesReceived++;
		width = _stats.width = _parser.Width();
		height = _stats.height = _parser.Height();

		// The decoder needs a keyframe to start (and the SPS/PPS before the very first one)
		if (_waitKeyframe)
		{
			if (!au.keyframe || (_source == nullptr && (!au.hasSps || width == 0)))
			{
				_stats.framesDropped++;
				return;
			}
			_waitKeyframe = false;
		}

		if (_source == nullptr)
		{
			_source = CreateSource(width, height);
			newSource = _source;
			Debug("First keyframe %dx%d\n", width, height);
		}

		if (_pendingRequest != nullptr)
		{
			// The MediaElement is waiting for this frame
			sample = MakeSample(au);
			request = _pendingRequest;
			deferral = _pendingDeferral;
			_pendingRequest = nullptr;
			_pendingDeferral = nullptr;
		}
		else
		{
			_queue.push_back(H264AccessUnit());
			H264AccessUnit &queued = _queue.back();
			queued.data.swap(au.data);
			queued.keyframe = au.keyframe;
			queued.hasSps = au.hasSps;

			// The MediaElement is late: keep the frames from the last keyframe, or wait for the next one
			if (_queue.size() > MAX_QUEUE)
			{
				size_t lastKey = _queue.size();
				for (size_t i = _queue.size(); i-- > 0;)
				{
					if (_queue[i].keyframe)
					{
						lastKey = i;
						break;
					}
				}
				if (lastKey == _queue.size())
				{
					_stats.framesDropped += (uint32_t)_queue.size();
					_queue.clear();
					_waitKeyframe = true;
				}
				else if (lastKey > 0)
				{
					_stats.framesDropped += (uint32_t)lastKey;
					_queue.erase(_queue.begin(), _queue.begin() + lastKey);
				}
			}
		}
	}

	// Outside of the lock: completing the deferral can request the next sample at once
	if (request != nullptr)
	{
		request->Sample = sample;
		deferral->Complete();
	}
	if (newSource != nullptr && _ready)
	{
		_ready(newSource, width, height);
	}
}

MediaStreamSource^ StreamPlayer::CreateSource(int width, int height)
{
	VideoEncodingProperties^ properties = VideoEncodingProperties::CreateH264();
	properties->Width = (unsigned int)width;
	properties->Height = (unsigned int)height;

	VideoStreamDescriptor^ descriptor = ref new VideoStreamDescriptor(properties);
	MediaStreamSource^ source = ref new MediaStreamSource(descriptor);
	source->CanSeek = false;		// live stream, no Duration
	TimeSpan zero;
	zero.Duration = 0;
	source->BufferTime = zero;		// no buffering: play the frames as they arrive

	std::weak_ptr<StreamPlayer> weak = shared_from_this();
	source->SampleRequested += ref new TypedEventHandler<MediaStreamSource^, MediaStreamSourceSampleRequestedEventArgs^>(
		[weak](MediaStreamSource^ sender, MediaStreamSourceSampleRequestedEventArgs^ args)
	{
		auto self = weak.lock();
		if (self)
		{
			self->OnSampleRequested(sender, args);
		}
		else
		{
			args->Request->Sample = nullptr; // end of stream
		}
	});
	source->Starting += ref new TypedEventHandler<MediaStreamSource^, MediaStreamSourceStartingEventArgs^>(
		[](MediaStreamSource^ sender, MediaStreamSourceStartingEventArgs^ args)
	{
		TimeSpan start;
		start.Duration = 0;
		args->Request->SetActualStartPosition(start);
	});
	return source;
}

void StreamPlayer::OnSampleRequested(MediaStreamSource^ sender, MediaStreamSourceSampleRequestedEventArgs^ args)
{
	MediaStreamSample^ sample = nullptr;
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (!_isStopped)
		{
			if (_queue.empty())
			{
				// No frame yet: answer when the next one arrives (OnAccessUnit)
				_pendingRequest = args->Request;
				_pendingDeferral = args->Request->GetDeferral();
				return;
			}
			sample = MakeSample(_queue.front());
			_queue.pop_front();
		}
	}
	args->Request->Sample = sample; // nullptr when stopped: end of stream
}

// Called with _lock held
MediaStreamSample^ StreamPlayer::MakeSample(H264AccessUnit &au)
{
	// A raw H.264 stream has no timestamps. The frame is timestamped when it's given to the MediaElement,
	// on the presentation clock: it's displayed at once, at the pace the server sends the frames.
	if (!_clockSynced && _stats.framesDelivered >= AUTO_SYNC_SAMPLES)
	{
		_clockSynced = true;
		_clockBaseTs = _lastTs + TS_STEP;
		_clockBaseQpc = Now();
	}
	int64_t ts;
	if (_clockSynced)
	{
		ts = _clockBaseTs + (Now() - _clockBaseQpc);
		if (ts <= _lastTs) ts = _lastTs + TS_STEP;
	}
	else
	{
		// Before the playback starts (preroll)
		ts = (_stats.framesDelivered == 0) ? 0 : _lastTs + TS_STEP;
	}
	_lastTs = ts;

	DataWriter^ writer = ref new DataWriter();
	writer->WriteBytes(ArrayReference<unsigned char>(au.data.data(), (unsigned int)au.data.size()));
	IBuffer^ buffer = writer->DetachBuffer();

	TimeSpan timestamp;
	timestamp.Duration = ts;
	MediaStreamSample^ sample = MediaStreamSample::CreateFromBuffer(buffer, timestamp);
	sample->KeyFrame = au.keyframe;
	_stats.framesDelivered++;
	return sample;
}

void StreamPlayer::SyncClock(TimeSpan position)
{
	std::lock_guard<std::mutex> guard(_lock);
	int64_t now = Now();
	int64_t target = position.Duration + TS_LEAD;
	if (_clockSynced)
	{
		int64_t current = _clockBaseTs + (now - _clockBaseQpc);
		int64_t drift = current - target;
		if (drift < 0) drift = -drift;
		if (drift <= TS_RESYNC) return;
		Debug("Clock resync, drift %d ms\n", (int)(drift / 10000));
	}
	_clockSynced = true;
	_clockBaseTs = target;
	_clockBaseQpc = now;
}

StreamPlayer::Stats StreamPlayer::GetStats()
{
	std::lock_guard<std::mutex> guard(_lock);
	Stats stats = _stats;
	stats.lastTimestamp = _lastTs;
	stats.queued = (uint32_t)_queue.size();
	stats.requestPending = (_pendingRequest != nullptr);
	return stats;
}

void StreamPlayer::Stop()
{
	Shutdown(nullptr, false);
}

void StreamPlayer::Shutdown(String^ reason, bool notify)
{
	StreamSocket^ socket = nullptr;
	MediaStreamSourceSampleRequest^ request = nullptr;
	MediaStreamSourceSampleRequestDeferral^ deferral = nullptr;
	{
		std::lock_guard<std::mutex> guard(_lock);
		if (_isStopped) return;
		_isStopped = true;
		socket = _socket;
		_socket = nullptr;
		request = _pendingRequest;
		deferral = _pendingDeferral;
		_pendingRequest = nullptr;
		_pendingDeferral = nullptr;
		_queue.clear();
	}

	if (request != nullptr)
	{
		request->Sample = nullptr; // end of stream
		deferral->Complete();
	}
	if (socket != nullptr)
	{
		delete socket; // Close(): ends a pending ConnectAsync/LoadAsync
	}
	if (notify && _stopped)
	{
		_stopped(reason);
	}
}
