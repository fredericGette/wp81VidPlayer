//
// VideoEngine.cpp
// Hardware decoder -> one-frame mailbox -> render thread -> SwapChainPanel. See VideoEngine.h.
//

#include "VideoEngine.h"

#include <windows.ui.xaml.media.dxinterop.h>
#include <stdarg.h>
#include <stdio.h>

using namespace wp81vidplayer;
using namespace Microsoft::WRL;

namespace
{
	LONGLONG Qpc()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	UINT ToPixels(float logical, float scale)
	{
		float pixels = logical * (scale > 0 ? scale : 1.0f) + 0.5f;
		return pixels < 8 ? 8 : (UINT)pixels;
	}
}

void wp81vidplayer::VideoLog(const char* format, ...)
{
	char buffer[256];
	va_list args;
	va_start(args, format);
	int len = vsnprintf_s(buffer, sizeof(buffer) - 1, _TRUNCATE, format, args);
	va_end(args);
	if (len < 0) len = (int)strlen(buffer);
	buffer[len] = '\n';
	buffer[len + 1] = 0;
	OutputDebugStringA(buffer);
}

VideoEngine::VideoEngine() :
	m_stream(0),
	m_waitKeyframe(true),
	m_panelWidth(0),
	m_panelHeight(0),
	m_scaleX(1),
	m_scaleY(1),
	m_resize(false),
	m_redraw(false),
	m_clear(false),
	m_stop(false),
	m_decodeSum(0),
	m_decodeMax(0),
	m_screenSum(0),
	m_screenMax(0),
	m_lastDropped(0),
	m_bufferWidth(0),
	m_bufferHeight(0),
	m_wake(nullptr),
	m_thread(nullptr)
{
	m_error[0] = 0;
	ZeroMemory(&m_stats, sizeof(m_stats));
	InitializeSRWLock(&m_decodeLock);
	InitializeSRWLock(&m_lock);
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	m_qpcFrequency = f.QuadPart;
}

VideoEngine::~VideoEngine()
{
	if (m_thread != nullptr)
	{
		AcquireSRWLockExclusive(&m_lock);
		m_stop = true;
		ReleaseSRWLockExclusive(&m_lock);
		Wake();
		WaitForSingleObjectEx(m_thread, INFINITE, FALSE);
		CloseHandle(m_thread);
	}
	if (m_wake != nullptr)
	{
		CloseHandle(m_wake);
	}
	m_mailbox.Clear();	// the surfaces go back to the decoder before it's destroyed
	if (m_d2dContext)
	{
		m_d2dContext->SetTarget(nullptr);
	}
}

bool VideoEngine::Fail(const char* what, HRESULT hr)
{
	_snprintf_s(m_error, sizeof(m_error), _TRUNCATE, "%s failed (hr=0x%08X)", what, (unsigned)hr);
	VideoLog("VideoEngine: %s", m_error);
	return false;
}

bool VideoEngine::Initialize()
{
	// BGRA: for Direct2D. Video support: for the hardware decoder (DXVA) and the video processor.
	UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
	D3D_FEATURE_LEVEL levels[] =
	{
		D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
		D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1
	};
	D3D_FEATURE_LEVEL level;
	HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels, ARRAYSIZE(levels),
		D3D11_SDK_VERSION, &m_device, &level, &m_context);
	VideoLog("VideoEngine: D3D11CreateDevice(hardware, video support) hr=0x%08X feature level 0x%X", (unsigned)hr, (unsigned)level);
	if (FAILED(hr)) return Fail("D3D11CreateDevice", hr);

	// The decoder uses the device from the read loop and from its own threads while the render thread draws.
	hr = m_device.As(&m_multithread);
	if (FAILED(hr)) return Fail("ID3D10Multithread", hr);
	m_multithread->SetMultithreadProtected(TRUE);

	D2D1_FACTORY_OPTIONS options = {};
	hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options, &m_d2dFactory);
	if (FAILED(hr)) return Fail("D2D1CreateFactory", hr);
	ComPtr<IDXGIDevice> dxgiDevice;
	hr = m_device.As(&dxgiDevice);
	if (FAILED(hr)) return Fail("IDXGIDevice", hr);
	hr = m_d2dFactory->CreateDevice(dxgiDevice.Get(), &m_d2dDevice);
	if (FAILED(hr)) return Fail("ID2D1Factory1::CreateDevice", hr);
	hr = m_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &m_d2dContext);
	if (FAILED(hr)) return Fail("ID2D1Device::CreateDeviceContext", hr);
	m_d2dContext->SetDpi(96.0f, 96.0f);	// draw in physical pixels

	if (!m_converter.Initialize(m_device.Get(), m_context.Get(), m_d2dContext.Get()))
	{
		return Fail("ID3D11VideoDevice (no video processor)", E_NOINTERFACE);
	}

	if (!m_decoder.Initialize(m_device.Get()))
	{
		_snprintf_s(m_error, sizeof(m_error), _TRUNCATE, "Hardware decoder: %s", m_decoder.Error());
		return false;
	}

	m_wake = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);	// auto-reset
	if (m_wake == nullptr) return Fail("CreateEventExW", HRESULT_FROM_WIN32(GetLastError()));
	m_thread = CreateThread(nullptr, 0, &VideoEngine::RenderThreadProc, this, 0, nullptr);
	if (m_thread == nullptr) return Fail("CreateThread", HRESULT_FROM_WIN32(GetLastError()));
	return true;
}

bool VideoEngine::AttachPanel(IUnknown* swapChainPanel)
{
	if (!m_device) return false;

	ComPtr<IDXGIDevice> dxgiDevice;
	ComPtr<IDXGIAdapter> adapter;
	ComPtr<IDXGIFactory2> factory;
	HRESULT hr = m_device.As(&dxgiDevice);
	if (SUCCEEDED(hr)) hr = dxgiDevice->GetAdapter(&adapter);
	if (SUCCEEDED(hr)) hr = adapter->GetParent(IID_PPV_ARGS(&factory));
	if (FAILED(hr)) return Fail("IDXGIFactory2", hr);

	AcquireSRWLockShared(&m_lock);
	UINT width = ToPixels(m_panelWidth, m_scaleX);
	UINT height = ToPixels(m_panelHeight, m_scaleY);
	ReleaseSRWLockShared(&m_lock);

	DXGI_SWAP_CHAIN_DESC1 desc = {};
	desc.Width = width;
	desc.Height = height;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	desc.BufferCount = 2;
	desc.Scaling = DXGI_SCALING_STRETCH;					// required for composition
	desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;		// required for composition
	desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
	ComPtr<IDXGISwapChain1> swapChain;
	hr = factory->CreateSwapChainForComposition(m_device.Get(), &desc, nullptr, &swapChain);
	VideoLog("VideoEngine: CreateSwapChainForComposition(%ux%u) hr=0x%08X", width, height, (unsigned)hr);
	if (FAILED(hr)) return Fail("CreateSwapChainForComposition", hr);

	ComPtr<ISwapChainPanelNative> native;
	hr = swapChainPanel->QueryInterface(IID_PPV_ARGS(&native));
	if (SUCCEEDED(hr)) hr = native->SetSwapChain(swapChain.Get());
	if (FAILED(hr)) return Fail("ISwapChainPanelNative::SetSwapChain", hr);

	AcquireSRWLockExclusive(&m_lock);
	m_swapChain = swapChain;
	m_bufferWidth = width;
	m_bufferHeight = height;
	m_resize = true;	// size and scale transform
	m_redraw = true;
	ReleaseSRWLockExclusive(&m_lock);
	Wake();
	return true;
}

void VideoEngine::SetPanelSize(float width, float height, float scaleX, float scaleY)
{
	AcquireSRWLockExclusive(&m_lock);
	m_panelWidth = width;
	m_panelHeight = height;
	if (scaleX > 0) m_scaleX = scaleX;
	if (scaleY > 0) m_scaleY = scaleY;
	m_resize = true;
	m_redraw = true;
	ReleaseSRWLockExclusive(&m_lock);
	Wake();
}

unsigned int VideoEngine::StartStream()
{
	AcquireSRWLockExclusive(&m_decodeLock);
	unsigned int stream = ++m_stream;
	// "-probesize 32 -analyzeduration 0": no analysis of the stream, the first keyframe starts the video
	m_waitKeyframe = true;
	m_decoder.Flush();
	ReleaseSRWLockExclusive(&m_decodeLock);
	m_mailbox.Clear();
	AcquireSRWLockExclusive(&m_lock);
	m_stats.videoWidth = m_stats.videoHeight = 0;	// until the first frame of this stream is displayed
	ReleaseSRWLockExclusive(&m_lock);
	return stream;
}

void VideoEngine::EndStream()
{
	AcquireSRWLockExclusive(&m_decodeLock);
	m_stream++;		// the frames of a read loop still running are ignored
	m_waitKeyframe = true;
	m_decoder.Flush();
	ReleaseSRWLockExclusive(&m_decodeLock);
	m_mailbox.Clear();

	AcquireSRWLockExclusive(&m_lock);
	m_clear = true;
	m_redraw = true;
	ReleaseSRWLockExclusive(&m_lock);
	Wake();
}

void VideoEngine::Decode(unsigned int stream, const H264AccessUnit& au, int width, int height)
{
	LONGLONG received = Qpc();

	AcquireSRWLockExclusive(&m_decodeLock);
	if (stream != m_stream)
	{
		ReleaseSRWLockExclusive(&m_decodeLock);
		return;
	}

	bool skip = m_waitKeyframe && !(au.keyframe && au.hasSps && width > 0 && height > 0);
	AcquireSRWLockExclusive(&m_lock);
	m_stats.received++;
	if (skip) m_stats.skipped++;
	ReleaseSRWLockExclusive(&m_lock);
	if (skip)
	{
		ReleaseSRWLockExclusive(&m_decodeLock);
		return;
	}
	if (m_waitKeyframe)
	{
		m_waitKeyframe = false;
		VideoLog("VideoEngine: first keyframe, SPS %dx%d, %u bytes", width, height, (unsigned)au.data.size());
	}

	// Don't hold the device lock while calling the decoder: it uses the device from its own threads too
	// (SetOutputType after a stream change deadlocked in wp81DxVidPlayer). The device is multithread protected.
	bool ok = true;
	if (au.hasSps && !m_decoder.IsConfiguredFor(width, height))
	{
		ok = m_decoder.Configure(width, height);
	}
	if (ok) ok = m_decoder.Decode(au.data.data(), au.data.size(), au.keyframe, received, [this](DecodedFrame& frame)
	{
		LONGLONG delay = frame.decodedQpc - frame.receivedQpc;
		AcquireSRWLockExclusive(&m_lock);
		m_stats.decoded++;
		m_decodeSum += delay;
		if (delay > m_decodeMax) m_decodeMax = delay;
		ReleaseSRWLockExclusive(&m_lock);

		// "-framedrop": replaces the frame not yet displayed, if any
		m_mailbox.Put(frame);
		Wake();
	});
	if (!ok)
	{
		// Restart at the next keyframe
		m_waitKeyframe = true;
		m_decoder.Flush();
	}
	ReleaseSRWLockExclusive(&m_decodeLock);
}

void VideoEngine::Trim()
{
	if (!m_device) return;
	m_multithread->Enter();
	m_context->ClearState();
	ComPtr<IDXGIDevice3> dxgiDevice;
	if (SUCCEEDED(m_device.As(&dxgiDevice)))
	{
		dxgiDevice->Trim();
	}
	m_multithread->Leave();
}

VideoEngine::Stats VideoEngine::TakeStats()
{
	LONG dropped = m_mailbox.Dropped();

	AcquireSRWLockExclusive(&m_lock);
	Stats stats = m_stats;
	double ms = 1000.0 / m_qpcFrequency;
	stats.decodeAvgMs = stats.decoded ? m_decodeSum * ms / stats.decoded : 0;
	stats.decodeMaxMs = m_decodeMax * ms;
	stats.screenAvgMs = stats.shown ? m_screenSum * ms / stats.shown : 0;
	stats.screenMaxMs = m_screenMax * ms;
	stats.dropped = (uint32_t)(dropped - m_lastDropped);
	m_lastDropped = dropped;
	m_stats.received = m_stats.skipped = m_stats.decoded = m_stats.shown = 0;	// videoWidth/Height stay
	m_decodeSum = m_decodeMax = m_screenSum = m_screenMax = 0;
	ReleaseSRWLockExclusive(&m_lock);
	return stats;
}

void VideoEngine::Wake()
{
	if (m_wake != nullptr) SetEvent(m_wake);
}

DWORD WINAPI VideoEngine::RenderThreadProc(void* context)
{
	static_cast<VideoEngine*>(context)->RenderLoop();
	return 0;
}

// "-vf setpts=0": no timestamps, no pacing. Woken by each decoded frame, the thread draws the newest one and
// presents it at the next vsync; the frames decoded during that wait replace each other in the mailbox.
void VideoEngine::RenderLoop()
{
	VideoLog("VideoEngine: render thread started");
	for (;;)
	{
		WaitForSingleObjectEx(m_wake, INFINITE, FALSE);

		AcquireSRWLockShared(&m_lock);
		bool stop = m_stop;
		ComPtr<IDXGISwapChain1> swapChain = m_swapChain;
		ReleaseSRWLockShared(&m_lock);
		if (stop) break;
		if (!swapChain) continue;

		m_multithread->Enter();
		bool present = Render();
		m_multithread->Leave();

		if (present)
		{
			// Outside of the device lock: Present waits for the vsync, the decoder must not wait for it
			HRESULT hr = swapChain->Present(1, 0);
			if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
			{
				VideoLog("VideoEngine: device lost (hr=0x%08X), rendering stopped", (unsigned)hr);
				break;	// rare on the phone: not handled
			}
		}
	}
	VideoLog("VideoEngine: render thread ended");
}

bool VideoEngine::ResizeSwapChain()
{
	AcquireSRWLockExclusive(&m_lock);
	UINT width = ToPixels(m_panelWidth, m_scaleX);
	UINT height = ToPixels(m_panelHeight, m_scaleY);
	float scaleX = m_scaleX;
	float scaleY = m_scaleY;
	m_resize = false;
	ReleaseSRWLockExclusive(&m_lock);

	if (width != m_bufferWidth || height != m_bufferHeight)
	{
		// All the references to the back buffers must be released first
		m_d2dContext->SetTarget(nullptr);
		m_target.Reset();
		HRESULT hr = m_swapChain->ResizeBuffers(2, width, height, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
		VideoLog("VideoEngine: ResizeBuffers(%ux%u) hr=0x%08X", width, height, (unsigned)hr);
		if (FAILED(hr)) return false;
		m_bufferWidth = width;
		m_bufferHeight = height;
	}

	// The swap chain is in physical pixels: scale it down to the logical pixels of the panel
	ComPtr<IDXGISwapChain2> swapChain2;
	if (SUCCEEDED(m_swapChain.As(&swapChain2)))
	{
		DXGI_MATRIX_3X2_F inverseScale = {};
		inverseScale._11 = 1.0f / scaleX;
		inverseScale._22 = 1.0f / scaleY;
		swapChain2->SetMatrixTransform(&inverseScale);
	}
	return true;
}

bool VideoEngine::Render()
{
	AcquireSRWLockExclusive(&m_lock);
	bool resize = m_resize;
	bool redraw = m_redraw;
	bool clear = m_clear;
	m_redraw = false;
	m_clear = false;
	ReleaseSRWLockExclusive(&m_lock);

	if (resize && !ResizeSwapChain()) return false;
	if (clear) m_converter.Forget();

	DecodedFrame frame;
	bool newFrame = m_mailbox.Take(frame);
	if (newFrame)
	{
		bool converted = m_converter.Convert(frame);
		LONGLONG delay = Qpc() - frame.receivedQpc;
		frame = DecodedFrame();	// the surface goes back to the decoder
		if (converted)
		{
			AcquireSRWLockExclusive(&m_lock);
			m_stats.shown++;
			m_screenSum += delay;
			if (delay > m_screenMax) m_screenMax = delay;
			m_stats.videoWidth = m_converter.VideoWidth();
			m_stats.videoHeight = m_converter.VideoHeight();
			ReleaseSRWLockExclusive(&m_lock);
		}
		else
		{
			newFrame = false;
		}
	}
	if (!newFrame && !redraw) return false;

	if (!m_target)
	{
		ComPtr<IDXGISurface> backBuffer;
		HRESULT hr = m_swapChain->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
		if (SUCCEEDED(hr))
		{
			D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
				D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
				D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
			hr = m_d2dContext->CreateBitmapFromDxgiSurface(backBuffer.Get(), &props, &m_target);
		}
		if (FAILED(hr))
		{
			VideoLog("VideoEngine: back buffer bitmap hr=0x%08X", (unsigned)hr);
			return false;
		}
		m_d2dContext->SetTarget(m_target.Get());
	}

	// Flip model: the back buffer must be drawn entirely at each frame
	m_d2dContext->BeginDraw();
	m_d2dContext->SetTransform(D2D1::Matrix3x2F::Identity());
	m_d2dContext->Clear(D2D1::ColorF(D2D1::ColorF::Black));
	ID2D1Bitmap1* video = m_converter.Bitmap();
	if (video != nullptr && m_converter.VideoWidth() > 0 && m_converter.VideoHeight() > 0)
	{
		// Fit the video in the panel, keeping its aspect ratio (black bars). The page rotates with the phone.
		float vw = (float)m_converter.VideoWidth();
		float vh = (float)m_converter.VideoHeight();
		float bw = (float)m_bufferWidth;
		float bh = (float)m_bufferHeight;
		float scale = bw / vw;
		if (bh / vh < scale) scale = bh / vh;
		float w = vw * scale;
		float h = vh * scale;
		float x = (bw - w) / 2;
		float y = (bh - h) / 2;
		m_d2dContext->DrawBitmap(video, D2D1::RectF(x, y, x + w, y + h), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
	}
	HRESULT hr = m_d2dContext->EndDraw();
	if (hr == D2DERR_RECREATE_TARGET)
	{
		m_d2dContext->SetTarget(nullptr);
		m_target.Reset();
		return false;
	}
	return SUCCEEDED(hr);
}
