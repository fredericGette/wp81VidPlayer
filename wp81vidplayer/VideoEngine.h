//
// VideoEngine.h
// Plays the H.264 access units with the lowest latency, like
//   ffplay -fflags nobuffer -flags low_delay -probesize 32 -analyzeduration 0 -framedrop -vf setpts=0 -f h264 tcp://<server>:5000
// - each access unit is decoded as soon as it's complete, by the hardware decoder (H264Decoder),
// - the decoded frame goes to a one-frame mailbox (a frame not yet displayed is replaced by a newer one),
// - a render thread takes the newest frame, converts it (VideoConverter), draws it with Direct2D in the swap chain
//   of a XAML SwapChainPanel, and presents it at the next vsync. No timestamps, no queue.
// Plain C++ + WRL (no C++/CX).
//

#pragma once

#include "FrameMailbox.h"
#include "H264Parser.h"
#include "VideoConverter.h"

namespace wp81vidplayer
{
	class VideoEngine
	{
	public:
		// Statistics since the last call of TakeStats
		struct Stats
		{
			uint32_t received;		// access units given to Decode
			uint32_t skipped;		// before the first keyframe with an SPS (or after a decoder error)
			uint32_t decoded;		// frames out of the decoder
			uint32_t shown;			// frames drawn and presented
			uint32_t dropped;		// decoded but replaced by a newer frame before being displayed
			double decodeAvgMs;		// access unit complete -> frame out of the decoder
			double decodeMaxMs;
			double screenAvgMs;		// access unit complete -> frame drawn, before Present (<= 1 vsync more)
			double screenMaxMs;
			uint32_t videoWidth;	// size of the video displayed (0 before the first frame)
			uint32_t videoHeight;
		};

		VideoEngine();
		~VideoEngine();

		// Creates the device, the decoder and the render thread. On failure, Error() tells why (no software fallback).
		bool Initialize();
		const char* Error() const { return m_error; }

		// UI thread: gives the swap chain to the SwapChainPanel (pass reinterpret_cast<IUnknown*>(panel)).
		bool AttachPanel(IUnknown* swapChainPanel);
		// UI thread: size of the panel (logical pixels) and its composition scale (physical pixels per logical pixel).
		void SetPanelSize(float width, float height, float scaleX, float scaleY);

		// A new connection: the stream starts at the next keyframe with an SPS. Returns the id to give to Decode.
		unsigned int StartStream();
		// End of the connection: black screen.
		void EndStream();
		// Read loop of the connection: decodes one complete access unit ("-fflags nobuffer").
		// width/height: picture size from the last SPS. Ignored if stream isn't the current one.
		void Decode(unsigned int stream, const H264AccessUnit& au, int width, int height);

		// Suspending: releases the temporary memory of the driver (IDXGIDevice3::Trim).
		void Trim();

		Stats TakeStats();

	private:
		static DWORD WINAPI RenderThreadProc(void* context);
		void RenderLoop();
		bool Render();				// render thread, device lock held
		bool ResizeSwapChain();		// render thread, device lock held
		void Wake();
		bool Fail(const char* what, HRESULT hr);

		char m_error[200];

		Microsoft::WRL::ComPtr<ID3D11Device>			m_device;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext>		m_context;
		Microsoft::WRL::ComPtr<ID3D10Multithread>		m_multithread;
		Microsoft::WRL::ComPtr<ID2D1Factory1>			m_d2dFactory;
		Microsoft::WRL::ComPtr<ID2D1Device>				m_d2dDevice;
		Microsoft::WRL::ComPtr<ID2D1DeviceContext>		m_d2dContext;
		Microsoft::WRL::ComPtr<IDXGISwapChain1>			m_swapChain;
		Microsoft::WRL::ComPtr<ID2D1Bitmap1>			m_target;		// back buffer (render thread)

		H264Decoder		m_decoder;		// m_decodeLock
		VideoConverter	m_converter;	// render thread
		FrameMailbox	m_mailbox;

		SRWLOCK			m_decodeLock;	// the decoder and the members below
		unsigned int	m_stream;		// id of the current stream
		bool			m_waitKeyframe;

		SRWLOCK			m_lock;			// the members below
		float			m_panelWidth;	// requested by the UI thread
		float			m_panelHeight;
		float			m_scaleX;
		float			m_scaleY;
		bool			m_resize;		// size changed: resize the swap chain
		bool			m_redraw;		// redraw without a new frame (size changed, end of stream)
		bool			m_clear;		// end of stream: forget the last frame
		bool			m_stop;
		Stats			m_stats;
		LONGLONG		m_decodeSum;	// QPC ticks
		LONGLONG		m_decodeMax;
		LONGLONG		m_screenSum;
		LONGLONG		m_screenMax;
		LONG			m_lastDropped;

		UINT			m_bufferWidth;	// size of the swap chain (render thread)
		UINT			m_bufferHeight;
		LONGLONG		m_qpcFrequency;
		HANDLE			m_wake;			// new frame or request for the render thread
		HANDLE			m_thread;
	};
}
