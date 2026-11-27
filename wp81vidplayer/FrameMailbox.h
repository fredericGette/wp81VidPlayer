#pragma once

// One-slot mailbox between the decoder (network thread) and the renderer: it only keeps the newest frame.
// "-framedrop" / "-vf setpts=0": a frame not yet displayed when the next one is decoded is dropped,
// so the screen always shows the most recent frame, at the next vsync.

#include "H264Decoder.h"

namespace wp81vidplayer
{
	class FrameMailbox
	{
	public:
		FrameMailbox() : m_hasFrame(false), m_dropped(0)
		{
			InitializeSRWLock(&m_lock);
		}

		void Put(DecodedFrame& frame)
		{
			DecodedFrame old;
			AcquireSRWLockExclusive(&m_lock);
			if (m_hasFrame)
			{
				old = m_frame;	// released after the lock: the surface goes back to the decoder
				m_dropped++;
			}
			m_frame = frame;
			m_hasFrame = true;
			ReleaseSRWLockExclusive(&m_lock);
		}

		bool Take(DecodedFrame& frame)
		{
			AcquireSRWLockExclusive(&m_lock);
			bool has = m_hasFrame;
			if (has)
			{
				frame = m_frame;
				m_frame = DecodedFrame();
				m_hasFrame = false;
			}
			ReleaseSRWLockExclusive(&m_lock);
			return has;
		}

		void Clear()
		{
			DecodedFrame old;
			AcquireSRWLockExclusive(&m_lock);
			old = m_frame;
			m_frame = DecodedFrame();
			m_hasFrame = false;
			ReleaseSRWLockExclusive(&m_lock);
		}

		// Frames dropped since the start (never displayed).
		LONG Dropped()
		{
			AcquireSRWLockShared(&m_lock);
			LONG n = m_dropped;
			ReleaseSRWLockShared(&m_lock);
			return n;
		}

	private:
		SRWLOCK			m_lock;
		DecodedFrame	m_frame;
		bool			m_hasFrame;
		LONG			m_dropped;
	};
}
