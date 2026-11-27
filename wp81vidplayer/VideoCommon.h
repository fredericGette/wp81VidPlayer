//
// VideoCommon.h
// Includes of the video engine (H264Decoder, VideoConverter, VideoEngine).
// These files are plain C++ + WRL (no C++/CX), compiled without the precompiled header.
//

#pragma once

#include <windows.h>

#include <wrl/client.h>

#include <d3d11_2.h>
#include <d3d10.h>		// ID3D10Multithread: serializes the immediate context between threads
#include <dxgi1_3.h>
#include <d2d1_2.h>

#include <stdint.h>
#include <memory>
#include <vector>

namespace wp81vidplayer
{
	// OutputDebugString, with a line break (VideoEngine.cpp).
	void VideoLog(const char* format, ...);
}
