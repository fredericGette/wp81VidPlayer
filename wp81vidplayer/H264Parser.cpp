//
// H264Parser.cpp
// Annex-B parser: start codes -> NAL units -> access units, and SPS decoding (picture size).
//

#include "H264Parser.h"

// NAL unit types (ITU-T H.264 table 7-1)
enum
{
	NAL_SLICE = 1,
	NAL_IDR = 5,
	NAL_SEI = 6,
	NAL_SPS = 7,
	NAL_PPS = 8,
	NAL_AUD = 9,
};

H264Parser::H264Parser(AccessUnitCallback callback) :
	_callback(callback), _scanPos(0), _nalStart(NO_NAL), _auHasVcl(false), _width(0), _height(0)
{
	_au.keyframe = false;
	_au.hasSps = false;
}

void H264Parser::Push(const uint8_t *data, size_t size)
{
	_buffer.insert(_buffer.end(), data, data + size);

	// Search the start codes 00 00 01 (a 4-byte start code 00 00 00 01 is a 00 followed by a 3-byte one).
	const uint8_t *b = _buffer.data();
	size_t n = _buffer.size();
	size_t i = _scanPos;
	while (i + 3 <= n)
	{
		if (b[i + 2] > 1)
		{
			i += 3; // no start code can contain this byte at positions i..i+2
		}
		else if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)
		{
			if (_nalStart != NO_NAL)
			{
				// End of the previous NAL unit. Remove the trailing zeros (first byte of a 4-byte start code).
				size_t end = i;
				while (end > _nalStart && b[end - 1] == 0) end--;
				if (end > _nalStart) OnNal(b + _nalStart, end - _nalStart);
			}
			_nalStart = i + 3;
			i += 3;
		}
		else
		{
			i++;
		}
	}
	_scanPos = i;

	// The NAL unit after the last start code is not complete yet, but its header already tells whether it begins
	// a new access unit: then the current one is complete, emit it now instead of when this NAL unit ends.
	// wp81vidcam sends the delimiter (AUD) of the next frame right after each frame: no wait for the next frame.
	if (_auHasVcl && _nalStart != NO_NAL && _nalStart < n && (b[_nalStart] & 0x80) == 0)
	{
		int type = b[_nalStart] & 0x1F;
		if (type == NAL_AUD || type == NAL_SEI || type == NAL_SPS || type == NAL_PPS || (type >= 14 && type <= 18))
		{
			EndAccessUnit();
		}
	}

	// Forget the bytes already handled: keep the current NAL unit (or the last bytes, which can be
	// the beginning of a start code).
	size_t keep = (_nalStart != NO_NAL) ? _nalStart : _scanPos;
	if (keep > 0)
	{
		_buffer.erase(_buffer.begin(), _buffer.begin() + keep);
		_scanPos -= keep;
		if (_nalStart != NO_NAL) _nalStart -= keep;
	}
}

void H264Parser::Flush()
{
	if (_nalStart != NO_NAL)
	{
		size_t end = _buffer.size();
		while (end > _nalStart && _buffer[end - 1] == 0) end--;
		if (end > _nalStart) OnNal(_buffer.data() + _nalStart, end - _nalStart);
	}
	_buffer.clear();
	_scanPos = 0;
	_nalStart = NO_NAL;
	EndAccessUnit();
}

void H264Parser::OnNal(const uint8_t *nal, size_t size)
{
	if ((nal[0] & 0x80) != 0) return; // forbidden_zero_bit: not a NAL unit

	int type = nal[0] & 0x1F;
	bool vcl = (type == NAL_SLICE || type == NAL_IDR);

	// First NAL unit of a new access unit (H.264 7.4.1.2.3)? wp81vidcam sends an access unit delimiter
	// before each frame; the other rules are for servers without delimiters.
	if (_auHasVcl)
	{
		bool newAu = false;
		if (type == NAL_AUD || type == NAL_SEI || type == NAL_SPS || type == NAL_PPS || (type >= 14 && type <= 18))
		{
			newAu = true;
		}
		else if (vcl && size > 1 && (nal[1] & 0x80) != 0)
		{
			newAu = true; // first_mb_in_slice == 0 (ue(v) "1"): first slice of a picture
		}
		if (newAu) EndAccessUnit();
	}

	static const uint8_t startCode[4] = { 0, 0, 0, 1 };
	_au.data.insert(_au.data.end(), startCode, startCode + 4);
	_au.data.insert(_au.data.end(), nal, nal + size);

	if (vcl) _auHasVcl = true;
	if (type == NAL_IDR) _au.keyframe = true;
	if (type == NAL_SPS)
	{
		_au.hasSps = true;
		int w, h;
		if (ParseSps(nal, size, w, h))
		{
			_width = w;
			_height = h;
		}
	}
}

void H264Parser::EndAccessUnit()
{
	// Emit only complete pictures; NAL units before the first slice stay in the access unit.
	if (_auHasVcl && _callback)
	{
		_callback(_au);
	}
	if (_auHasVcl)
	{
		_au.data.clear();
		_au.keyframe = false;
		_au.hasSps = false;
		_auHasVcl = false;
	}
}

////////////////////////////////////
// SPS decoding

namespace
{
	// Bit reader on the RBSP (emulation prevention bytes removed)
	class BitReader
	{
	public:
		BitReader(const std::vector<uint8_t> &data) : _data(data), _pos(0), _error(false) {}

		bool Error() const { return _error; }

		uint32_t U(int bits)
		{
			uint32_t v = 0;
			for (int k = 0; k < bits; k++)
			{
				if (_pos >= _data.size() * 8)
				{
					_error = true;
					return 0;
				}
				v = (v << 1) | ((_data[_pos / 8] >> (7 - (_pos % 8))) & 1);
				_pos++;
			}
			return v;
		}

		// Exp-Golomb unsigned
		uint32_t UE()
		{
			int zeros = 0;
			while (U(1) == 0)
			{
				if (_error || ++zeros > 31)
				{
					_error = true;
					return 0;
				}
			}
			if (zeros == 0) return 0;
			return ((1u << zeros) - 1) + U(zeros);
		}

		// Exp-Golomb signed
		int32_t SE()
		{
			uint32_t k = UE();
			return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
		}

	private:
		const std::vector<uint8_t> &_data;
		size_t _pos;
		bool _error;
	};

	void SkipScalingList(BitReader &r, int size)
	{
		int lastScale = 8;
		int nextScale = 8;
		for (int j = 0; j < size; j++)
		{
			if (nextScale != 0)
			{
				int delta = r.SE();
				nextScale = (lastScale + delta + 256) % 256;
			}
			lastScale = (nextScale == 0) ? lastScale : nextScale;
		}
	}
}

bool H264Parser::ParseSps(const uint8_t *nal, size_t size, int &width, int &height)
{
	if (size < 4 || (nal[0] & 0x1F) != NAL_SPS) return false;

	// RBSP: remove the emulation prevention bytes (00 00 03 -> 00 00)
	std::vector<uint8_t> rbsp;
	rbsp.reserve(size);
	int zeros = 0;
	for (size_t i = 1; i < size; i++)
	{
		if (zeros >= 2 && nal[i] == 3)
		{
			zeros = 0;
			continue;
		}
		zeros = (nal[i] == 0) ? zeros + 1 : 0;
		rbsp.push_back(nal[i]);
	}

	BitReader r(rbsp);
	uint32_t profileIdc = r.U(8);
	r.U(8); // constraint flags
	r.U(8); // level_idc
	r.UE(); // seq_parameter_set_id

	uint32_t chromaFormatIdc = 1;
	uint32_t separateColourPlane = 0;
	if (profileIdc == 100 || profileIdc == 110 || profileIdc == 122 || profileIdc == 244 || profileIdc == 44 ||
		profileIdc == 83 || profileIdc == 86 || profileIdc == 118 || profileIdc == 128 || profileIdc == 138 ||
		profileIdc == 139 || profileIdc == 134 || profileIdc == 135)
	{
		chromaFormatIdc = r.UE();
		if (chromaFormatIdc == 3) separateColourPlane = r.U(1);
		r.UE(); // bit_depth_luma_minus8
		r.UE(); // bit_depth_chroma_minus8
		r.U(1); // qpprime_y_zero_transform_bypass_flag
		if (r.U(1)) // seq_scaling_matrix_present_flag
		{
			int count = (chromaFormatIdc != 3) ? 8 : 12;
			for (int i = 0; i < count; i++)
			{
				if (r.U(1)) SkipScalingList(r, i < 6 ? 16 : 64);
			}
		}
	}

	r.UE(); // log2_max_frame_num_minus4
	uint32_t pocType = r.UE();
	if (pocType == 0)
	{
		r.UE(); // log2_max_pic_order_cnt_lsb_minus4
	}
	else if (pocType == 1)
	{
		r.U(1); // delta_pic_order_always_zero_flag
		r.SE(); // offset_for_non_ref_pic
		r.SE(); // offset_for_top_to_bottom_field
		uint32_t cycle = r.UE();
		if (cycle > 255) return false;
		for (uint32_t i = 0; i < cycle; i++) r.SE();
	}
	r.UE(); // max_num_ref_frames
	r.U(1); // gaps_in_frame_num_value_allowed_flag
	uint32_t widthInMbs = r.UE() + 1;
	uint32_t heightInMapUnits = r.UE() + 1;
	uint32_t frameMbsOnly = r.U(1);
	if (!frameMbsOnly) r.U(1); // mb_adaptive_frame_field_flag
	r.U(1); // direct_8x8_inference_flag

	uint32_t cropLeft = 0, cropRight = 0, cropTop = 0, cropBottom = 0;
	if (r.U(1)) // frame_cropping_flag
	{
		cropLeft = r.UE();
		cropRight = r.UE();
		cropTop = r.UE();
		cropBottom = r.UE();
	}
	if (r.Error()) return false;

	int w = (int)(widthInMbs * 16);
	int h = (int)((2 - frameMbsOnly) * heightInMapUnits * 16);

	uint32_t chromaArrayType = separateColourPlane ? 0 : chromaFormatIdc;
	int cropUnitX = 1;
	int cropUnitY = (int)(2 - frameMbsOnly);
	if (chromaArrayType != 0)
	{
		cropUnitX = (chromaFormatIdc == 1 || chromaFormatIdc == 2) ? 2 : 1;
		cropUnitY *= (chromaFormatIdc == 1) ? 2 : 1;
	}
	w -= (int)(cropLeft + cropRight) * cropUnitX;
	h -= (int)(cropTop + cropBottom) * cropUnitY;
	if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;

	width = w;
	height = h;
	return true;
}
