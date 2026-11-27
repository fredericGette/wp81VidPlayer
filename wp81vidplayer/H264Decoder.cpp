#include "H264Decoder.h"

#include <codecapi.h>
#include <stdio.h>

using namespace wp81vidplayer;
using namespace Microsoft::WRL;

// LoadLibraryExW is hidden by the phone partition of the SDK headers (exported by kernelbase, WindowsPhoneCore.lib).
extern "C" __declspec(dllimport) HMODULE WINAPI LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags);

namespace
{
	// CLSID_CMSH264DecoderMFT (wmcodecdsp.h, not in the phone SDK): "Microsoft H264 Video Decoder MFT", msmpeg2vdec.dll
	const CLSID CLSID_MSH264DecoderMFT = { 0x62CE7E72, 0x4C71, 0x4D20, { 0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D } };

	// 30 fps in 100 ns units: only used to give the decoder increasing timestamps.
	const LONGLONG FRAME_DURATION = 333333;

	LONGLONG Qpc()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}
}

H264Decoder::H264Decoder() :
	m_resetToken(0),
	m_mfStarted(false),
	m_configured(false),
	m_streaming(false),
	m_inWidth(0),
	m_inHeight(0),
	m_width(0),
	m_height(0),
	m_sampleTime(0),
	m_decoderName("none"),
	m_pendingNext(0)
{
	m_error[0] = 0;
	ZeroMemory(&m_crop, sizeof(m_crop));
	ZeroMemory(m_pending, sizeof(m_pending));
}

H264Decoder::~H264Decoder()
{
	if (m_mft)
	{
		m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
		m_mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, 0);
		m_mft.Reset();
	}
	m_deviceManager.Reset();
	if (m_mfStarted)
	{
		MFShutdown();
	}
}

bool H264Decoder::Fail(const char* what, HRESULT hr)
{
	_snprintf_s(m_error, sizeof(m_error), _TRUNCATE, "%s failed (hr=0x%08X)", what, (unsigned)hr);
	VideoLog("H264Decoder: %s", m_error);
	return false;
}

// The MFT is normally created with CoCreateInstance. If the AppContainer refuses it, the class factory is taken
// directly from msmpeg2vdec.dll (as wp81LaunchApp does for AppXExecutionClient.dll).
bool H264Decoder::CreateMft()
{
	HRESULT hr = CoCreateInstance(CLSID_MSH264DecoderMFT, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_mft));
	VideoLog("H264Decoder: CoCreateInstance(Microsoft H264 Video Decoder MFT) hr=0x%08X", (unsigned)hr);
	if (SUCCEEDED(hr))
	{
		m_decoderName = "msmpeg2vdec (CoCreateInstance)";
		return true;
	}

	HMODULE dll = LoadLibraryExW(L"msmpeg2vdec.dll", nullptr, 0);
	if (dll == nullptr)
	{
		return Fail("LoadLibraryExW(msmpeg2vdec.dll)", HRESULT_FROM_WIN32(GetLastError()));
	}
	typedef HRESULT (STDAPICALLTYPE *DllGetClassObjectFn)(REFCLSID, REFIID, void**);
	DllGetClassObjectFn getClassObject = reinterpret_cast<DllGetClassObjectFn>(GetProcAddress(dll, "DllGetClassObject"));
	if (getClassObject == nullptr)
	{
		return Fail("GetProcAddress(DllGetClassObject)", HRESULT_FROM_WIN32(GetLastError()));
	}
	ComPtr<IClassFactory> factory;
	hr = getClassObject(CLSID_MSH264DecoderMFT, IID_PPV_ARGS(&factory));
	if (FAILED(hr))
	{
		return Fail("DllGetClassObject(H264 decoder)", hr);
	}
	hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&m_mft));
	if (FAILED(hr))
	{
		return Fail("IClassFactory::CreateInstance(H264 decoder)", hr);
	}
	m_decoderName = "msmpeg2vdec (DllGetClassObject)";
	VideoLog("H264Decoder: created through DllGetClassObject");
	return true;
}

bool H264Decoder::Initialize(ID3D11Device* device)
{
	HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
	if (FAILED(hr)) return Fail("MFStartup", hr);
	m_mfStarted = true;

	hr = MFCreateDXGIDeviceManager(&m_resetToken, &m_deviceManager);
	if (FAILED(hr)) return Fail("MFCreateDXGIDeviceManager", hr);
	hr = m_deviceManager->ResetDevice(device, m_resetToken);
	if (FAILED(hr)) return Fail("IMFDXGIDeviceManager::ResetDevice", hr);

	if (!CreateMft()) return false;

	ComPtr<IMFAttributes> attributes;
	hr = m_mft->GetAttributes(&attributes);
	if (FAILED(hr)) return Fail("IMFTransform::GetAttributes", hr);

	UINT32 d3d11Aware = 0;
	attributes->GetUINT32(MF_SA_D3D11_AWARE, &d3d11Aware);
	VideoLog("H264Decoder: MF_SA_D3D11_AWARE=%u", d3d11Aware);
	if (!d3d11Aware) return Fail("MF_SA_D3D11_AWARE (the decoder doesn't support Direct3D 11)", E_NOTIMPL);

	// "-flags low_delay": one frame out for each frame in, without waiting to fill the picture buffer
	// (CODECAPI_AVLowLatencyMode and MF_LOW_LATENCY are the same GUID).
	hr = attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE);
	VideoLog("H264Decoder: CODECAPI_AVLowLatencyMode=TRUE hr=0x%08X", (unsigned)hr);

	// Hardware decoding: the decoder creates its DXVA decoder and its output textures on our device.
	hr = m_mft->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(m_deviceManager.Get()));
	VideoLog("H264Decoder: MFT_MESSAGE_SET_D3D_MANAGER hr=0x%08X", (unsigned)hr);
	if (FAILED(hr)) return Fail("MFT_MESSAGE_SET_D3D_MANAGER (no hardware decoding)", hr);

	// The media types are set at the first keyframe, when the size of the video is known (Configure).
	VideoLog("H264Decoder: ready (hardware, %s)", m_decoderName);
	return true;
}

bool H264Decoder::Configure(int width, int height)
{
	if (m_streaming)
	{
		m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
		m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
		m_streaming = false;
	}
	m_configured = false;

	ComPtr<IMFMediaType> inputType;
	HRESULT hr = MFCreateMediaType(&inputType);
	if (FAILED(hr)) return Fail("MFCreateMediaType", hr);
	inputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
	inputType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
	inputType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
	if (width > 0 && height > 0)
	{
		MFSetAttributeSize(inputType.Get(), MF_MT_FRAME_SIZE, (UINT32)width, (UINT32)height);
	}
	MFSetAttributeRatio(inputType.Get(), MF_MT_FRAME_RATE, 30, 1);
	MFSetAttributeRatio(inputType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
	hr = m_mft->SetInputType(0, inputType.Get(), 0);
	VideoLog("H264Decoder: SetInputType(H264 %dx%d) hr=0x%08X", width, height, (unsigned)hr);
	if (FAILED(hr)) return Fail("IMFTransform::SetInputType(H264)", hr);

	if (!NegotiateOutputType()) return false;

	MFT_OUTPUT_STREAM_INFO info = {};
	hr = m_mft->GetOutputStreamInfo(0, &info);
	if (FAILED(hr)) return Fail("IMFTransform::GetOutputStreamInfo", hr);
	VideoLog("H264Decoder: output stream flags 0x%08X", (unsigned)info.dwFlags);
	if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES)))
	{
		return Fail("output samples not provided by the decoder (software decoding?)", E_UNEXPECTED);
	}

	m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
	m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
	m_streaming = true;
	m_configured = true;
	m_inWidth = width;
	m_inHeight = height;
	return true;
}

// Chooses the output type (NV12 or 420O), and reads the size of the frames (after a stream change, the actual size of the video).
bool H264Decoder::NegotiateOutputType()
{
	// NV12 if offered. With a D3D manager the decoder of the phone only offers 420O (DXGI_FORMAT_420_OPAQUE):
	// an opaque hardware layout, which only the video processor can read. That's what the renderer uses.
	ComPtr<IMFMediaType> nv12, opaque;
	for (DWORD i = 0; ; i++)
	{
		ComPtr<IMFMediaType> available;
		if (FAILED(m_mft->GetOutputAvailableType(0, i, &available))) break;
		GUID subtype = {};
		available->GetGUID(MF_MT_SUBTYPE, &subtype);
		VideoLog("H264Decoder: output type %u: %.4s", (unsigned)i, (const char*)&subtype.Data1);
		if (subtype == MFVideoFormat_NV12 && !nv12) nv12 = available;
		if (subtype == MFVideoFormat_420O && !opaque) opaque = available;
	}
	ComPtr<IMFMediaType> type = nv12 ? nv12 : opaque;
	if (!type) return Fail("no NV12 or 420O output type", MF_E_INVALIDMEDIATYPE);
	{
		HRESULT hr = m_mft->SetOutputType(0, type.Get(), 0);
		if (FAILED(hr)) return Fail("IMFTransform::SetOutputType", hr);
		VideoLog("H264Decoder: output %s", nv12 ? "NV12" : "420O (opaque)");

		UINT32 width = 0, height = 0;
		MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &width, &height);
		m_width = width;
		m_height = height;
		m_crop.left = 0;
		m_crop.top = 0;
		m_crop.right = (LONG)width;
		m_crop.bottom = (LONG)height;

		MFVideoArea area = {};
		if (SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), nullptr)) ||
			SUCCEEDED(type->GetBlob(MF_MT_GEOMETRIC_APERTURE, (UINT8*)&area, sizeof(area), nullptr)))
		{
			if (area.Area.cx > 0 && area.Area.cy > 0)
			{
				m_crop.left = area.OffsetX.value;
				m_crop.top = area.OffsetY.value;
				m_crop.right = m_crop.left + area.Area.cx;
				m_crop.bottom = m_crop.top + area.Area.cy;
			}
		}
		VideoLog("H264Decoder: output %ux%u, visible (%ld,%ld)-(%ld,%ld)", width, height,
			m_crop.left, m_crop.top, m_crop.right, m_crop.bottom);
		return true;
	}
}

bool H264Decoder::Decode(const uint8_t* data, size_t size, bool keyframe, LONGLONG receivedQpc, const FrameCallback& onFrame)
{
	if (!m_configured) return Fail("Decode before Configure", E_UNEXPECTED);
	ComPtr<IMFMediaBuffer> buffer;
	HRESULT hr = MFCreateMemoryBuffer((DWORD)size, &buffer);
	if (FAILED(hr)) return Fail("MFCreateMemoryBuffer", hr);
	BYTE* bytes = nullptr;
	hr = buffer->Lock(&bytes, nullptr, nullptr);
	if (FAILED(hr)) return Fail("IMFMediaBuffer::Lock", hr);
	memcpy(bytes, data, size);
	buffer->Unlock();
	buffer->SetCurrentLength((DWORD)size);

	ComPtr<IMFSample> sample;
	hr = MFCreateSample(&sample);
	if (FAILED(hr)) return Fail("MFCreateSample", hr);
	sample->AddBuffer(buffer.Get());
	sample->SetSampleTime(m_sampleTime);
	sample->SetSampleDuration(FRAME_DURATION);
	if (keyframe)
	{
		sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE);
	}

	m_pending[m_pendingNext].sampleTime = m_sampleTime;
	m_pending[m_pendingNext].receivedQpc = receivedQpc;
	m_pendingNext = (m_pendingNext + 1) % PENDING_COUNT;
	m_sampleTime += FRAME_DURATION;

	hr = m_mft->ProcessInput(0, sample.Get(), 0);
	if (hr == MF_E_NOTACCEPTING)
	{
		// The decoder has frames to output first.
		if (!Drain(onFrame)) return false;
		hr = m_mft->ProcessInput(0, sample.Get(), 0);
	}
	if (FAILED(hr)) return Fail("IMFTransform::ProcessInput", hr);

	// "-fflags nobuffer": take the decoded frame(s) out immediately.
	return Drain(onFrame);
}

bool H264Decoder::Drain(const FrameCallback& onFrame)
{
	for (;;)
	{
		MFT_OUTPUT_DATA_BUFFER output = {};
		output.dwStreamID = 0;
		DWORD status = 0;
		HRESULT hr = m_mft->ProcessOutput(0, 1, &output, &status);
		if (output.pEvents)
		{
			output.pEvents->Release();
		}
		ComPtr<IMFSample> sample;
		sample.Attach(output.pSample);

		if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT)
		{
			return true;
		}
		if (hr == MF_E_TRANSFORM_STREAM_CHANGE)
		{
			if (!NegotiateOutputType()) return false;
			continue;
		}
		if (FAILED(hr)) return Fail("IMFTransform::ProcessOutput", hr);
		if (!sample) continue;

		DecodedFrame frame;
		frame.decodedQpc = Qpc();
		frame.receivedQpc = frame.decodedQpc;
		LONGLONG time = 0;
		if (SUCCEEDED(sample->GetSampleTime(&time)))
		{
			for (int i = 0; i < PENDING_COUNT; i++)
			{
				if (m_pending[i].sampleTime == time && m_pending[i].receivedQpc != 0)
				{
					frame.receivedQpc = m_pending[i].receivedQpc;
					break;
				}
			}
		}

		ComPtr<IMFMediaBuffer> buffer;
		hr = sample->GetBufferByIndex(0, &buffer);
		if (FAILED(hr)) return Fail("IMFSample::GetBufferByIndex", hr);
		ComPtr<IMFDXGIBuffer> dxgiBuffer;
		hr = buffer.As(&dxgiBuffer);
		if (FAILED(hr)) return Fail("output is not a DXGI buffer (software decoding?)", hr);
		hr = dxgiBuffer->GetResource(IID_PPV_ARGS(&frame.texture));
		if (FAILED(hr)) return Fail("IMFDXGIBuffer::GetResource", hr);
		dxgiBuffer->GetSubresourceIndex(&frame.subresource);

		frame.sample = sample;
		frame.width = m_width;
		frame.height = m_height;
		frame.crop = m_crop;
		onFrame(frame);
	}
}

void H264Decoder::Flush()
{
	if (m_mft)
	{
		m_mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
	}
	ZeroMemory(m_pending, sizeof(m_pending));
	m_pendingNext = 0;
}
