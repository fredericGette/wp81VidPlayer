//
// VideoConverter.h
// The D3D11 video processor (hardware) converts the decoded surface (420O, readable only by the video processor)
// into a BGRA texture of the size of the video, wrapped in a Direct2D bitmap.
// Render thread only, with the device lock held (the decoder uses the same device).
//

#pragma once

#include "H264Decoder.h"

namespace wp81vidplayer
{
	class VideoConverter
	{
	public:
		VideoConverter();
		bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context, ID2D1DeviceContext* d2dContext);

		// Converts the frame into the RGB bitmap. Returns false on error (logged).
		bool Convert(const DecodedFrame& frame);

		// The last converted frame (nullptr before the first one).
		ID2D1Bitmap1* Bitmap() const { return m_hasFrame ? m_bitmap.Get() : nullptr; }
		void Forget() { m_hasFrame = false; }	// end of the stream: black screen
		UINT VideoWidth() const { return m_outWidth; }
		UINT VideoHeight() const { return m_outHeight; }

	private:
		bool Configure(const DecodedFrame& frame);
		ID3D11VideoProcessorInputView* GetInputView(ID3D11Texture2D* texture, UINT subresource);

		Microsoft::WRL::ComPtr<ID3D11Device>					m_device;
		Microsoft::WRL::ComPtr<ID2D1DeviceContext>				m_d2dContext;
		Microsoft::WRL::ComPtr<ID3D11VideoDevice>				m_videoDevice;
		Microsoft::WRL::ComPtr<ID3D11VideoContext>				m_videoContext;
		Microsoft::WRL::ComPtr<ID3D11VideoProcessorEnumerator>	m_enumerator;
		Microsoft::WRL::ComPtr<ID3D11VideoProcessor>			m_processor;
		Microsoft::WRL::ComPtr<ID3D11Texture2D>					m_rgbTexture;
		Microsoft::WRL::ComPtr<ID3D11VideoProcessorOutputView>	m_outputView;
		Microsoft::WRL::ComPtr<ID2D1Bitmap1>					m_bitmap;

		// Input views of the decoder's surfaces (texture array slices), created once.
		struct InputView
		{
			Microsoft::WRL::ComPtr<ID3D11Texture2D>					texture;
			UINT													subresource;
			Microsoft::WRL::ComPtr<ID3D11VideoProcessorInputView>	view;
		};
		std::vector<InputView>	m_inputViews;

		UINT	m_inWidth;		// decoded surface
		UINT	m_inHeight;
		RECT	m_crop;
		UINT	m_outWidth;		// visible video = RGB texture
		UINT	m_outHeight;
		UINT	m_frameIndex;
		bool	m_hasFrame;
	};
}
