#pragma once

// Hardware H.264 decoding with the "Microsoft H264 Video Decoder MFT" (msmpeg2vdec.dll).
// Given a DXGI device manager, the MFT decodes with DXVA (the video hardware of the phone) and
// outputs Direct3D 11 textures (420O on the phone): the frames never go through the CPU.
// Used by one thread at a time (VideoEngine serializes it). The Direct3D device must be multithread protected.

#include "VideoCommon.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>

#include <functional>

namespace wp81vidplayer
{
	// A decoded frame: a slice of the decoder's texture array, owned by the MFT's sample.
	// Releasing the sample gives the surface back to the decoder.
	struct DecodedFrame
	{
		Microsoft::WRL::ComPtr<IMFSample>		sample;
		Microsoft::WRL::ComPtr<ID3D11Texture2D>	texture;
		UINT		subresource;	// array slice of the texture
		UINT		width;			// size of the decoded surface (multiple of 16)
		UINT		height;
		RECT		crop;			// visible area (from the SPS cropping)
		LONGLONG	receivedQpc;	// QPC when the access unit was complete
		LONGLONG	decodedQpc;		// QPC when the decoder output the frame
	};

	class H264Decoder
	{
	public:
		typedef std::function<void(DecodedFrame& frame)> FrameCallback;

		H264Decoder();
		~H264Decoder();

		// Creates the MFT and binds it to the Direct3D device (hardware decoding).
		// Returns false (and sets Error()) if the hardware path isn't available: there's no software fallback.
		bool Initialize(ID3D11Device* device);

		// Sets the media types for the size of the video (from the SPS), before the first frame and when the size changes.
		bool Configure(int width, int height);
		bool IsConfiguredFor(int width, int height) const { return m_configured && width == m_inWidth && height == m_inHeight; }

		// Decodes one access unit (Annex-B, start codes included). Calls onFrame for each frame output.
		// Returns false on a decoder error.
		bool Decode(const uint8_t* data, size_t size, bool keyframe, LONGLONG receivedQpc, const FrameCallback& onFrame);

		// Drops the frames in the decoder (new connection: the next stream starts with a keyframe).
		void Flush();

		const char* Error() const { return m_error; }
		const char* DecoderName() const { return m_decoderName; }

	private:
		bool CreateMft();
		bool NegotiateOutputType();
		bool Drain(const FrameCallback& onFrame);
		bool Fail(const char* what, HRESULT hr);

		Microsoft::WRL::ComPtr<IMFTransform>			m_mft;
		Microsoft::WRL::ComPtr<IMFDXGIDeviceManager>	m_deviceManager;
		UINT		m_resetToken;
		bool		m_mfStarted;
		bool		m_configured;
		bool		m_streaming;
		int			m_inWidth;
		int			m_inHeight;
		UINT		m_width;
		UINT		m_height;
		RECT		m_crop;
		LONGLONG	m_sampleTime;		// synthetic timestamps (raw H.264 has none)
		char		m_error[160];
		const char*	m_decoderName;

		// Input sample time -> QPC of reception, to measure the decoding delay of each output frame.
		struct Pending { LONGLONG sampleTime; LONGLONG receivedQpc; };
		static const int PENDING_COUNT = 32;
		Pending		m_pending[PENDING_COUNT];
		int			m_pendingNext;
	};
}
