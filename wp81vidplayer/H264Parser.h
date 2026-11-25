//
// H264Parser.h
// Cuts a raw H.264 Annex-B byte stream (as sent by "wp81vidcam -p") into access units (one per frame).
// Plain C++ (no WinRT), compiled without the precompiled header.
//

#pragma once

#include <cstdint>
#include <cstddef>
#include <functional>
#include <vector>

struct H264AccessUnit
{
	std::vector<uint8_t> data;	// NAL units of the frame, each one preceded by a 00 00 00 01 start code
	bool keyframe;				// contains an IDR slice
	bool hasSps;				// contains a sequence parameter set (SPS)
};

class H264Parser
{
public:
	typedef std::function<void(H264AccessUnit &au)> AccessUnitCallback;

	explicit H264Parser(AccessUnitCallback callback);

	// Appends bytes received from the network. Calls the callback for each complete access unit.
	void Push(const uint8_t *data, size_t size);
	// End of the stream: emits the last access unit.
	void Flush();

	// Size of the video, from the last SPS (0 until an SPS has been seen)
	int Width() const { return _width; }
	int Height() const { return _height; }

	// Decodes the size of the picture from an SPS NAL unit (nal[0] is the NAL header).
	static bool ParseSps(const uint8_t *nal, size_t size, int &width, int &height);

private:
	void OnNal(const uint8_t *nal, size_t size);
	void EndAccessUnit();

	AccessUnitCallback _callback;
	std::vector<uint8_t> _buffer;	// bytes not yet split into NAL units
	size_t _scanPos;				// where to continue searching for a start code in _buffer
	size_t _nalStart;				// start of the current NAL unit in _buffer (after its start code), or NO_NAL
	H264AccessUnit _au;				// access unit being built
	bool _auHasVcl;					// the access unit already contains a slice
	int _width;
	int _height;

	static const size_t NO_NAL = (size_t)-1;
};
