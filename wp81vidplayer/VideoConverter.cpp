//
// VideoConverter.cpp
// Decoded surface -> (VideoProcessorBlt) -> BGRA texture -> Direct2D bitmap. From wp81DxVidPlayer (VideoRenderer).
//

#include "VideoConverter.h"

using namespace wp81vidplayer;
using namespace Microsoft::WRL;

namespace
{
	const size_t MAX_INPUT_VIEWS = 32;
}

VideoConverter::VideoConverter() :
	m_inWidth(0),
	m_inHeight(0),
	m_outWidth(0),
	m_outHeight(0),
	m_frameIndex(0),
	m_hasFrame(false)
{
	ZeroMemory(&m_crop, sizeof(m_crop));
}

bool VideoConverter::Initialize(ID3D11Device* device, ID3D11DeviceContext* context, ID2D1DeviceContext* d2dContext)
{
	m_device = device;
	m_d2dContext = d2dContext;
	HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&m_videoDevice));
	if (SUCCEEDED(hr))
	{
		hr = context->QueryInterface(IID_PPV_ARGS(&m_videoContext));
	}
	VideoLog("VideoConverter: ID3D11VideoDevice/ID3D11VideoContext hr=0x%08X", (unsigned)hr);
	return SUCCEEDED(hr);
}

// (Re)creates the video processor and the RGB texture for the size of the frames.
bool VideoConverter::Configure(const DecodedFrame& frame)
{
	m_inputViews.clear();
	m_bitmap.Reset();
	m_outputView.Reset();
	m_rgbTexture.Reset();
	m_processor.Reset();
	m_enumerator.Reset();
	m_hasFrame = false;

	m_inWidth = frame.width;
	m_inHeight = frame.height;
	m_crop = frame.crop;
	m_outWidth = (UINT)(frame.crop.right - frame.crop.left);
	m_outHeight = (UINT)(frame.crop.bottom - frame.crop.top);

	D3D11_VIDEO_PROCESSOR_CONTENT_DESC content = {};
	content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
	content.InputFrameRate.Numerator = 30;
	content.InputFrameRate.Denominator = 1;
	content.InputWidth = m_inWidth;
	content.InputHeight = m_inHeight;
	content.OutputFrameRate = content.InputFrameRate;
	content.OutputWidth = m_outWidth;
	content.OutputHeight = m_outHeight;
	content.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;

	HRESULT hr = m_videoDevice->CreateVideoProcessorEnumerator(&content, &m_enumerator);
	VideoLog("VideoConverter: CreateVideoProcessorEnumerator(%ux%u -> %ux%u) hr=0x%08X", m_inWidth, m_inHeight, m_outWidth, m_outHeight, (unsigned)hr);
	if (FAILED(hr)) return false;

	hr = m_videoDevice->CreateVideoProcessor(m_enumerator.Get(), 0, &m_processor);
	VideoLog("VideoConverter: CreateVideoProcessor hr=0x%08X", (unsigned)hr);
	if (FAILED(hr)) return false;

	D3D11_TEXTURE2D_DESC desc = {};
	desc.Width = m_outWidth;
	desc.Height = m_outHeight;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	hr = m_device->CreateTexture2D(&desc, nullptr, &m_rgbTexture);
	if (FAILED(hr))
	{
		VideoLog("VideoConverter: CreateTexture2D(BGRA %ux%u) hr=0x%08X", m_outWidth, m_outHeight, (unsigned)hr);
		return false;
	}

	D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDesc = {};
	outputDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
	outputDesc.Texture2D.MipSlice = 0;
	hr = m_videoDevice->CreateVideoProcessorOutputView(m_rgbTexture.Get(), m_enumerator.Get(), &outputDesc, &m_outputView);
	VideoLog("VideoConverter: CreateVideoProcessorOutputView hr=0x%08X", (unsigned)hr);
	if (FAILED(hr)) return false;

	ComPtr<IDXGISurface> surface;
	hr = m_rgbTexture.As(&surface);
	if (SUCCEEDED(hr))
	{
		D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
			D2D1_BITMAP_OPTIONS_NONE,
			D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
		hr = m_d2dContext->CreateBitmapFromDxgiSurface(surface.Get(), &props, &m_bitmap);
	}
	VideoLog("VideoConverter: CreateBitmapFromDxgiSurface hr=0x%08X", (unsigned)hr);
	if (FAILED(hr)) return false;

	// Source: the visible part of the decoded surface; destination: the whole RGB texture.
	RECT dest = { 0, 0, (LONG)m_outWidth, (LONG)m_outHeight };
	m_videoContext->VideoProcessorSetStreamFrameFormat(m_processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
	m_videoContext->VideoProcessorSetStreamSourceRect(m_processor.Get(), 0, TRUE, &m_crop);
	m_videoContext->VideoProcessorSetStreamDestRect(m_processor.Get(), 0, TRUE, &dest);
	m_videoContext->VideoProcessorSetOutputTargetRect(m_processor.Get(), TRUE, &dest);

	// H.264 from the phone's encoder: BT.601, studio range (16-235). Output: full range RGB.
	D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputColor = {};
	inputColor.YCbCr_Matrix = 0;	// BT.601
	inputColor.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
	m_videoContext->VideoProcessorSetStreamColorSpace(m_processor.Get(), 0, &inputColor);
	D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputColor = {};
	outputColor.RGB_Range = 0;		// 0-255
	m_videoContext->VideoProcessorSetOutputColorSpace(m_processor.Get(), &outputColor);

	// No automatic processing (denoise, edge enhancement...): it costs time.
	m_videoContext->VideoProcessorSetStreamAutoProcessingMode(m_processor.Get(), 0, FALSE);
	return true;
}

ID3D11VideoProcessorInputView* VideoConverter::GetInputView(ID3D11Texture2D* texture, UINT subresource)
{
	for (size_t i = 0; i < m_inputViews.size(); i++)
	{
		if (m_inputViews[i].texture.Get() == texture && m_inputViews[i].subresource == subresource)
		{
			return m_inputViews[i].view.Get();
		}
	}
	if (m_inputViews.size() >= MAX_INPUT_VIEWS)
	{
		m_inputViews.clear();	// the decoder reallocated its surfaces
	}

	D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc = {};
	desc.FourCC = 0;
	desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
	desc.Texture2D.MipSlice = 0;
	desc.Texture2D.ArraySlice = subresource;
	InputView entry;
	HRESULT hr = m_videoDevice->CreateVideoProcessorInputView(texture, m_enumerator.Get(), &desc, &entry.view);
	if (FAILED(hr))
	{
		VideoLog("VideoConverter: CreateVideoProcessorInputView(slice %u) hr=0x%08X", subresource, (unsigned)hr);
		return nullptr;
	}
	entry.texture = texture;
	entry.subresource = subresource;
	m_inputViews.push_back(entry);
	return entry.view.Get();
}

bool VideoConverter::Convert(const DecodedFrame& frame)
{
	if (!m_videoContext || !frame.texture) return false;

	if (frame.width != m_inWidth || frame.height != m_inHeight ||
		frame.crop.left != m_crop.left || frame.crop.top != m_crop.top ||
		frame.crop.right != m_crop.right || frame.crop.bottom != m_crop.bottom || !m_processor)
	{
		if (!Configure(frame))
		{
			m_processor.Reset();	// try again with the next frame
			return false;
		}
	}

	ID3D11VideoProcessorInputView* inputView = GetInputView(frame.texture.Get(), frame.subresource);
	if (inputView == nullptr) return false;

	D3D11_VIDEO_PROCESSOR_STREAM stream = {};
	stream.Enable = TRUE;
	stream.pInputSurface = inputView;
	HRESULT hr = m_videoContext->VideoProcessorBlt(m_processor.Get(), m_outputView.Get(), m_frameIndex++, 1, &stream);
	if (FAILED(hr))
	{
		VideoLog("VideoConverter: VideoProcessorBlt hr=0x%08X", (unsigned)hr);
		return false;
	}
	m_hasFrame = true;
	return true;
}
