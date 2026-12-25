#include "StudioModel.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>

#include "Bc7Decompress.h"
#include "ModelCrypt.h"

namespace cso_gui
{
	namespace
	{
		// DecodeTextureName() of the reference engine: a "$" name is fullbright
		// and its second character selects culling (bit 0: set = cull). The
		// third/fourth characters select the blend mode and bit 1 of the second
		// character enables depth writes.
		bool DecodeDollarTextureState(const char *name, bool &fullbright, bool &twoSided,
			StudioModel::TextureBlendMode *blendMode = nullptr, bool *depthWrite = nullptr)
		{
			fullbright = false;
			twoSided = false;
			if (blendMode)
				*blendMode = StudioModel::TextureBlendMode::None;
			if (depthWrite)
				*depthWrite = true;
			if (!name || name[0] != '$' || name[1] == '\0' || name[2] == '\0')
				return false;
			const auto b1 = static_cast<unsigned char>(name[1]);
			fullbright = true;
			twoSided = (b1 & 1) == 0;
			if (depthWrite)
				*depthWrite = (b1 & 2) != 0;
			if (blendMode)
			{
				StudioModel::TextureBlendMode blend = StudioModel::TextureBlendMode::None;
				const char c2 = static_cast<char>(
					std::tolower(static_cast<unsigned char>(name[2])));
				if (c2 == 'a')
					blend = StudioModel::TextureBlendMode::Alpha;
				else if (c2 == 'b')
				{
					const char c3 = static_cast<char>(
						std::tolower(static_cast<unsigned char>(name[3])));
					blend = c3 == 'a'
						? StudioModel::TextureBlendMode::AdditiveAlpha
						: StudioModel::TextureBlendMode::Additive;
				}
				*blendMode = blend;
			}
			return true;
		}

		bool DecodeDollarTextureStateAnywhere(const char *name, bool &fullbright, bool &twoSided,
			StudioModel::TextureBlendMode *blendMode = nullptr, bool *depthWrite = nullptr)
		{
			fullbright = false;
			twoSided = false;
			if (blendMode)
				*blendMode = StudioModel::TextureBlendMode::None;
			if (depthWrite)
				*depthWrite = true;
			if (!name)
				return false;
			const char *dollar = std::strchr(name, '$');
			if (!dollar || std::strlen(dollar) <= 4)
				return false;
			return DecodeDollarTextureState(dollar, fullbright, twoSided, blendMode, depthWrite);
		}

		constexpr int kStudioHeaderId = 0x54534449;  // "IDST" little-endian
		constexpr int kStudioVersionDecrypted = 9;  // ICE model after decryption
		constexpr int kStudioVersion10 = 10;
		constexpr int kStudioVersion11 = 11;
		// 2026 CSO update: same header/bone/hitbox/sequence layout, new texture
		// and geometry blocks (see ParseTextures2026 / ParseBodyParts2026).
		constexpr int kStudioVersion2026 = 2026;

		constexpr int kMaxBoneName = 32;
		constexpr int kMaxTextureName = 64;
		constexpr int kMaxSubModelName = 64;
		constexpr int kMaxBodyPartName = 64;
		constexpr int kMaxSequenceLabel = 32;

		constexpr size_t kPaletteBytes = 256 * 3;

		// Offsets within studiohdr_t (version 10/11). All int32.
		constexpr int kOffId = 0;
		constexpr int kOffVersion = 4;
		constexpr int kOffName = 8;
		constexpr int kOffLength = 72;
		constexpr int kOffNumBones = 140;
		constexpr int kOffBoneIndex = 144;
		constexpr int kOffNumTextures = 180;
		constexpr int kOffTextureIndex = 184;
		constexpr int kOffTextureDataIndex = 188;
		constexpr int kOffNumSkinRef = 192;
		constexpr int kOffNumSkinFamilies = 196;
		constexpr int kOffSkinIndex = 200;
		constexpr int kOffNumBodyParts = 204;
		constexpr int kOffBodyPartIndex = 208;
		constexpr int kOffNumSeq = 164;
		constexpr int kOffSeqIndex = 168;

		std::string ReadFixedString(const uint8_t *p, size_t maxLen)
		{
			if (!p)
				return {};
			size_t n = 0;
			while (n < maxLen && p[n] != '\0')
				++n;
			return std::string(reinterpret_cast<const char *>(p), n);
		}

		bool InRange(size_t offset, size_t count, size_t total)
		{
			return offset <= total && count <= total - offset;
		}

		// mstudioanim_t record layouts. Classic: six uint16 stream offsets.
		// 2026 update: six uint32 offsets. The stride is a per-sequence
		// property -- a 2026 .seq can hold 24-byte and 12-byte sequences --
		// so it is detected from the data, never assumed from the group.
		constexpr size_t kAnimStrideShort = 12;
		constexpr size_t kAnimStrideLong = 24;

		std::uint32_t AnimRecordOffset(const uint8_t *data, size_t record,
			size_t stride, size_t axis)
		{
			if (stride == kAnimStrideLong)
			{
				std::uint32_t offset;
				std::memcpy(&offset, data + record + axis * 4, sizeof(offset));
				return offset;
			}
			std::uint16_t offset;
			std::memcpy(&offset, data + record + axis * 2, sizeof(offset));
			return offset;
		}

		// True when every non-empty channel stream of the
		// numblends * numBones records at localAnimIndex decodes to at
		// least numframes frames and stays inside `size`.
		bool AnimTableFits(const uint8_t *data, size_t size, size_t localAnimIndex,
			int numblends, int numframes, size_t numBones, size_t stride)
		{
			const size_t totalRecords = static_cast<size_t>(numblends) * numBones;
			if (totalRecords > size / stride ||
				!InRange(localAnimIndex, totalRecords * stride, size))
				return false;
			for (size_t r = 0; r < totalRecords; ++r)
			{
				const size_t record = localAnimIndex + r * stride;
				for (size_t axis = 0; axis < 6; ++axis)
				{
					const std::uint32_t offset =
						AnimRecordOffset(data, record, stride, axis);
					if (offset == 0)
						continue;
					size_t pos = record + offset;
					int covered = 0;
					while (covered < numframes)
					{
						if (!InRange(pos, 2, size))
							return false;
						const std::uint8_t valid = data[pos];
						const std::uint8_t total = data[pos + 1];
						if (total == 0)
							return false;
						covered += total;
						pos += 2 + static_cast<size_t>(valid) * 2;
					}
					if (pos > size)
						return false;  // last span's values run past EOF
				}
			}
			return true;
		}

		// True when at least one channel of the table has a stream. A fully
		// static table (all offsets zero) decodes the same for any skeleton,
		// so it says nothing about whether the file belongs to this model.
		bool AnimTableHasStreams(const uint8_t *data, size_t size,
			size_t localAnimIndex, int numblends, size_t numBones, size_t stride)
		{
			const size_t totalRecords = static_cast<size_t>(numblends) * numBones;
			if (totalRecords > size / stride ||
				!InRange(localAnimIndex, totalRecords * stride, size))
				return false;
			for (size_t r = 0; r < totalRecords; ++r)
			{
				const size_t record = localAnimIndex + r * stride;
				for (size_t axis = 0; axis < 6; ++axis)
					if (AnimRecordOffset(data, record, stride, axis) != 0)
						return true;
			}
			return false;
		}

		// Record stride of one sequence: the classic 12-byte layout is tried
		// first, then the 24-byte one (a seqdesc with flag 2, the 2026 marker
		// for 32-bit offsets, makes the wide layout go first). A layout counts
		// only when the streams start right after its record table -- with the
		// wrong stride the offsets point into unrelated bytes and that never
		// lines up -- and when every channel decodes to numframes frames.
		// Returns 0 when neither fits (file made for another skeleton), 12
		// when the sequence has no animation data at all (a static pose reads
		// the same with either stride).
		size_t DetectAnimStride(const uint8_t *data, size_t size,
			size_t localAnimIndex, int numblends, int numframes, size_t numBones,
			bool preferWide = false)
		{
			if (data == nullptr || numblends <= 0 || numframes <= 0 || numBones == 0)
				return kAnimStrideShort;

			const size_t totalRecords = static_cast<size_t>(numblends) * numBones;
			const size_t order[2] = { preferWide ? kAnimStrideLong : kAnimStrideShort,
				preferWide ? kAnimStrideShort : kAnimStrideLong };
			bool staticPose = false;
			for (const size_t stride : order)
			{
				if (totalRecords > size / stride ||
					!InRange(localAnimIndex, totalRecords * stride, size))
					continue;

				size_t lowestStream = std::numeric_limits<size_t>::max();
				for (size_t r = 0; r < totalRecords; ++r)
				{
					const size_t record = localAnimIndex + r * stride;
					for (size_t axis = 0; axis < 6; ++axis)
					{
						const std::uint32_t offset =
							AnimRecordOffset(data, record, stride, axis);
						if (offset != 0)
							lowestStream = std::min(lowestStream, record + offset);
					}
				}
				if (lowestStream == std::numeric_limits<size_t>::max())
				{
					staticPose = true;  // no streams: says nothing about the stride
					continue;
				}
				if (lowestStream != localAnimIndex + totalRecords * stride)
					continue;
				if (AnimTableFits(data, size, localAnimIndex, numblends,
					numframes, numBones, stride))
					return stride;
			}
			return staticPose ? kAnimStrideShort : 0;
		}

		// Bilinear filtering blends the colour channels of the transparent
		// texels into their opaque neighbours, so a keyed-out hole that keeps
		// the key colour in its RGB paints a bright fringe along every cut-out
		// at close range (cyan around resident_zombi_origin's seams, yellow
		// around the palette-keyed tears of the classic models). Spread the
		// colour of the surrounding opaque texels into the transparent ones:
		// alpha stays 0, so the holes still work, but the interpolation no
		// longer pulls the key colour back in. One pass matches the 2x2
		// footprint of the filter; the second covers diagonals and mip levels.
		void BleedCutoutColour(QImage &image)
		{
			const int width = image.width();
			const int height = image.height();
			if (width < 2 || height < 2)
				return;
			const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
			std::vector<uint32_t> source(count);
			std::vector<uint32_t> pixels(count);
			for (int pass = 0; pass < 2; ++pass)
			{
				std::memcpy(source.data(), image.constBits(), count * sizeof(uint32_t));
				pixels = source;
				bool changed = false;
				for (int y = 0; y < height; ++y)
				{
					for (int x = 0; x < width; ++x)
					{
						const size_t at = static_cast<size_t>(y) * static_cast<size_t>(width) +
							static_cast<size_t>(x);
						if ((source[at] >> 24) != 0)
							continue;
						uint32_t r = 0, g = 0, b = 0;
						int n = 0;
						for (int dy = -1; dy <= 1; ++dy)
						{
							const int ny = y + dy;
							if (ny < 0 || ny >= height)
								continue;
							for (int dx = -1; dx <= 1; ++dx)
							{
								const int nx = x + dx;
								if (nx < 0 || nx >= width)
									continue;
								const uint32_t neighbour = source[static_cast<size_t>(ny) *
									static_cast<size_t>(width) + static_cast<size_t>(nx)];
								if ((neighbour >> 24) == 0)
									continue;
								r += (neighbour >> 16) & 0xFFu;
								g += (neighbour >> 8) & 0xFFu;
								b += neighbour & 0xFFu;
								++n;
							}
						}
						if (n == 0)
							continue;
						// Alpha stays 0 -- only the colour is replaced.
						pixels[at] = ((r / static_cast<uint32_t>(n)) << 16) |
							((g / static_cast<uint32_t>(n)) << 8) |
							(b / static_cast<uint32_t>(n));
						changed = true;
					}
				}
				if (!changed)
					break;
				std::memcpy(image.bits(), pixels.data(), count * sizeof(uint32_t));
			}
		}

		bool StartsWithNoCase(const std::string &text, const char *prefix)
		{
			size_t i = 0;
			for (; prefix[i] != '\0'; ++i)
			{
				if (i >= text.size())
					return false;
				const unsigned char a = static_cast<unsigned char>(text[i]);
				const unsigned char b = static_cast<unsigned char>(prefix[i]);
				const unsigned char lowerA = (a >= 'A' && a <= 'Z') ? a - 'A' + 'a' : a;
				const unsigned char lowerB = (b >= 'A' && b <= 'Z') ? b - 'A' + 'a' : b;
				if (lowerA != lowerB)
					return false;
			}
			return true;
		}

		// Should palette index 255 be cut out of a paletted texture? The MDL
		// declares that with the masked flag (0x40), but part of CSO's artwork
		// relies on the key colour without the flag, so three independent
		// signals identify those. Anything else is ordinary art that happens to
		// use index 255 -- white paper on a briefing board, the black tyres of a
		// Humvee, pastel cardboard -- and keying it would punch visible holes.
		//   - the `$20` material prefix. It marks the masked material: almost
		//     every `$20` texture in the corpus carries the flag, and the same
		//     texture ships with and without it ($20_flyzombie_hand in
		//     v_knife_zombieflying_trans vs v_zombibomb_fly_trans);
		//   - a pure chroma key colour: max channel near 255 and min near 0
		//     (pc_zombi's yellow, the cake's blue, buffclass20s2ct_head's red);
		//   - a near-black key colour, but only when the texels read as a
		//     background, i.e. at least half of them connect to the image
		//     border. Scattered black texels are shading in the artwork
		//     (humvee's tyres, dust/sand noise on terrain).
		// Number of texels of `slot` that are 4-connected to the picture border.
		// A key colour paints the background and therefore reaches the edge of
		// the sheet; a colour used inside the artwork does not.
		size_t BorderConnectedTexels(const uint8_t *indices, int width, int height,
			uint8_t slot)
		{
			const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
			std::vector<uint8_t> seen(count, 0);
			std::vector<size_t> stack;
			const auto push = [&](int x, int y)
			{
				if (x < 0 || y < 0 || x >= width || y >= height)
					return;
				const size_t p = static_cast<size_t>(y) * static_cast<size_t>(width) +
					static_cast<size_t>(x);
				if (indices[p] == slot && !seen[p])
				{
					seen[p] = 1;
					stack.push_back(p);
				}
			};
			for (int x = 0; x < width; ++x)
			{
				push(x, 0);
				push(x, height - 1);
			}
			for (int y = 0; y < height; ++y)
			{
				push(0, y);
				push(width - 1, y);
			}
			size_t connected = 0;
			while (!stack.empty())
			{
				const size_t p = stack.back();
				stack.pop_back();
				++connected;
				const int x = static_cast<int>(p % static_cast<size_t>(width));
				const int y = static_cast<int>(p / static_cast<size_t>(width));
				push(x - 1, y);
				push(x + 1, y);
				push(x, y - 1);
				push(x, y + 1);
			}
			return connected;
		}

		bool ShouldKeyIndex255(const std::string &name, uint8_t red, uint8_t green,
			uint8_t blue, const uint8_t *indices, int width, int height)
		{
			const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
			size_t index255 = 0;
			for (size_t p = 0; p < count; ++p)
				if (indices[p] == 255) ++index255;
			// Nothing to key, or the whole picture is index 255: a solid quad
			// such as ef_dvhammer2's white flash sheets. Keying that would erase
			// the effect instead of cutting out a background.
			if (index255 == 0 || index255 == count)
				return false;
			if (StartsWithNoCase(name, "$20"))
				return true;

			const int maxChannel = std::max({ static_cast<int>(red),
				static_cast<int>(green), static_cast<int>(blue) });
			const int minChannel = std::min({ static_cast<int>(red),
				static_cast<int>(green), static_cast<int>(blue) });
			if (maxChannel >= 224 && minChannel <= 32)
				return true;
			if (maxChannel > 64)
				return false;

			// Near-black key: the index-255 texels have to read as a
			// background (see BorderConnectedTexels). Scattered black texels
			// are shading in the artwork (humvee's tyres, dust/sand noise).
			return BorderConnectedTexels(indices, width, height, 255) * 2 >= index255;
		}

		// Palette slot to cut out of a masked texture that no longer contains
		// index 255. Some newer models were re-quantised and lost the key along
		// the way: S23_Psycho_Zombie_hand.bmp, the replacement for
		// v_knife_y25s3psycho's y25s3psycho_hand, kept the masked flag and the
		// yellow sleeve background, but the colour now sits at slot 100 as
		// (252,199,5) while index 255 is unused. The key is the dominant pure
		// chroma colour (max channel near 255, min near 0) whose texels run
		// into the picture border. In the same texture the blade's fire colours
		// (424 and 163 texels, none on the border) and in
		// common_a_brokenmdl03.bmp a red/orange gradient that covers the strip
		// do not qualify. Returns -1 when nothing convincing is found; the
		// texture then stays opaque.
		int RequantisedKeySlot(const uint8_t *indices, const uint8_t *palette,
			int width, int height)
		{
			const size_t count = static_cast<size_t>(width) * static_cast<size_t>(height);
			size_t histogram[256] = {};
			for (size_t p = 0; p < count; ++p)
				++histogram[indices[p]];

			int best = -1;
			int second = -1;
			for (int slot = 0; slot < 255; ++slot)
			{
				if (histogram[slot] < 200)
					continue;
				const int r = palette[slot * 3 + 0];
				const int g = palette[slot * 3 + 1];
				const int b = palette[slot * 3 + 2];
				if (std::max({ r, g, b }) < 224 || std::min({ r, g, b }) > 32)
					continue;
				if (best < 0 || histogram[slot] > histogram[best])
				{
					second = best;
					best = slot;
				}
				else if (second < 0 || histogram[slot] > histogram[second])
					second = slot;
			}

			// The key covers a background-sized part of the sheet, and it is
			// clearly more common than the next chroma colour: the artwork's
			// fire/glow tones come in comparable amounts and sit next to each
			// other in the palette.
			if (best < 0 || histogram[best] * 100 < count * 2)
				return -1;
			if (second >= 0 && histogram[best] < histogram[second] * 4)
				return -1;
			if (BorderConnectedTexels(indices, width, height,
				static_cast<uint8_t>(best)) * 2 < histogram[best])
				return -1;
			return best;
		}
	}

	struct StudioModel::Header
	{
		int numBones = 0;
		int boneIndex = 0;
		int numTextures = 0;
		int textureIndex = 0;
		int textureDataIndex = 0;
		int numSkinRef = 0;
		int numSkinFamilies = 0;
		int skinIndex = 0;
		int numBodyParts = 0;
		int bodyPartIndex = 0;
		int numSeq = 0;
		int seqIndex = 0;
	};

	const uint8_t *StudioModel::Ptr(int offset) const
	{
		if (offset < 0 || !InRange(static_cast<size_t>(offset), 1, size_))
			throw std::runtime_error("model: offset out of range");
		return base_ + offset;
	}

	int32_t StudioModel::Int(int offset) const
	{
		if (offset < 0 || !InRange(static_cast<size_t>(offset), sizeof(int32_t), size_))
			throw std::runtime_error("model: int read out of range");
		int32_t value;
		std::memcpy(&value, base_ + offset, sizeof(value));
		return value;
	}

	float StudioModel::Float(int offset) const
	{
		if (offset < 0 || !InRange(static_cast<size_t>(offset), sizeof(float), size_))
			throw std::runtime_error("model: float read out of range");
		float value;
		std::memcpy(&value, base_ + offset, sizeof(value));
		return value;
	}

	void StudioModel::Load(const std::vector<uint8_t> &data)
	{
		valid_ = false;
		version_ = 0;
		encrypted_ = false;
		name_.clear();
		bones_.clear();
		bodyParts_.clear();
		textures_.clear();
		sequences_.clear();
		decodedSequences_.clear();
		attachments_.clear();
		worldBones_.clear();
		inverseRest_.clear();
		skinRefs_.clear();
		skinFamilyCount_ = 0;

		if (data.size() < 244)
			throw std::runtime_error("model: file too small to be a studio model");

		// ICE-encrypted CSO models (header version 20/21) keep their texture
		// pixels and vertex arrays encrypted. Decrypt a private copy so the
		// caller's bytes stay untouched; `decrypted` is declared before the
		// guard below, so it outlives every use of base_.
		std::vector<uint8_t> decrypted;
		const std::vector<uint8_t> *bytes = &data;
		const int encryptedVersion = cso_pak::ModelCrypt::EncryptedVersion(data);
		if (encryptedVersion != 0)
		{
			decrypted = data;
			if (cso_pak::ModelCrypt::Decrypt(decrypted) != cso_pak::ModelCrypt::Result::Success)
				throw std::runtime_error("model: cannot decrypt ICE-encrypted model (version " +
					std::to_string(encryptedVersion) + ")");
			bytes = &decrypted;
			encrypted_ = true;
		}

		base_ = bytes->data();
		size_ = bytes->size();
		// base_/size_ point into the caller's buffer (or `decrypted`): reset
		// them on every exit path, including exceptions from the Parse* steps.
		struct BaseGuard
		{
			StudioModel &model;
			~BaseGuard() { model.base_ = nullptr; model.size_ = 0; }
		} baseGuard{ *this };

		if (Int(kOffId) != kStudioHeaderId)
			throw std::runtime_error("model: not a studio model (bad IDST magic)");

		version_ = Int(kOffVersion);
		// 9 is what the decrypted form of an ICE model carries (see
		// ModelCrypt); same layout as 10 for everything parsed here.
		if (version_ != kStudioVersionDecrypted && version_ != kStudioVersion10 &&
			version_ != kStudioVersion11 && version_ != kStudioVersion2026)
			throw std::runtime_error("model: unsupported studio version " + std::to_string(version_));
		if (encrypted_)
			version_ = encryptedVersion;  // report what is on disk (20/21)

		name_ = ReadFixedString(Ptr(kOffName), 64);

		Header h;
		h.numBones = Int(kOffNumBones);
		h.boneIndex = Int(kOffBoneIndex);
		h.numTextures = Int(kOffNumTextures);
		h.textureIndex = Int(kOffTextureIndex);
		h.textureDataIndex = Int(kOffTextureDataIndex);
		h.numSkinRef = Int(kOffNumSkinRef);
		h.numSkinFamilies = Int(kOffNumSkinFamilies);
		h.skinIndex = Int(kOffSkinIndex);
		h.numBodyParts = Int(kOffNumBodyParts);
		h.bodyPartIndex = Int(kOffBodyPartIndex);
		h.numSeq = Int(kOffNumSeq);
		h.seqIndex = Int(kOffSeqIndex);

		ParseBones(h);
		if (version_ == kStudioVersion2026)
		{
			ParseTextures2026(h);
			ParseSkins(h);
			ParseBodyParts2026(h);
		}
		else
		{
			ParseTextures(h);
			ParseSkins(h);
			ParseBodyParts(h);
		}
		ParseSequences(h);
		ParseAttachments();

		// base_ pointed into the caller's byte vector (often a temporary
		// like found.extract()), so it dangles as soon as Load returns.
		// Nothing reads it after parsing -- null it so any future misuse
		// crashes loudly instead of reading freed memory.
		base_ = nullptr;

		valid_ = true;
	}

	void StudioModel::ParseBones(const Header &h)
	{
		bones_.clear();
		if (h.numBones <= 0 || h.boneIndex <= 0)
			return;

		const size_t stride = kMaxBoneName + 4 + 4 + 6 * 4 + 6 * 4 + 6 * 4;
		if (!InRange(static_cast<size_t>(h.boneIndex),
			stride * static_cast<size_t>(h.numBones), size_))
			throw std::runtime_error("model: bone table out of range");

		bones_.reserve(static_cast<size_t>(h.numBones));
		for (int i = 0; i < h.numBones; ++i)
		{
			const int off = h.boneIndex + i * static_cast<int>(stride);
			Bone bone;
			bone.name = ReadFixedString(Ptr(off), kMaxBoneName);
			bone.parent = Int(off + kMaxBoneName);
			const int valueOff = off + kMaxBoneName + 4 + 4 + 6 * 4;
			bone.position.x = Float(valueOff);
			bone.position.y = Float(valueOff + 4);
			bone.position.z = Float(valueOff + 8);
			bone.rotation.x = Float(valueOff + 12);
			bone.rotation.y = Float(valueOff + 16);
			bone.rotation.z = Float(valueOff + 20);
			for (int s = 0; s < 6; ++s)
				bone.scale[static_cast<size_t>(s)] = Float(valueOff + 24 + s * 4);
			bones_.push_back(std::move(bone));
		}
	}

	void StudioModel::ParseTextures(const Header &h)
	{
		textures_.clear();
		if (h.numTextures <= 0 || h.textureIndex <= 0)
			return;

		const size_t stride = kMaxTextureName + 4 + 4 + 4 + 4;  // name, flags, w, h, index
		if (!InRange(static_cast<size_t>(h.textureIndex),
			stride * static_cast<size_t>(h.numTextures), size_))
			throw std::runtime_error("model: texture table out of range");

		for (int i = 0; i < h.numTextures; ++i)
		{
			const int off = h.textureIndex + i * static_cast<int>(stride);
			Texture tex;
			tex.name = ReadFixedString(Ptr(off), kMaxTextureName);
			tex.envMapToken = EnvMapTokenFromTextureName(tex.name);
			DecodeDollarTextureState(tex.name.c_str(), tex.fullbright, tex.twoSided);
			tex.flags = Int(off + kMaxTextureName);
			tex.width = Int(off + kMaxTextureName + 4);
			tex.height = Int(off + kMaxTextureName + 8);
			const int index = Int(off + kMaxTextureName + 12);

			if (tex.width <= 0 || tex.height <= 0 || tex.width > 8192 || tex.height > 8192)
				throw std::runtime_error("model: invalid texture dimensions");
			if (index < 0 || !InRange(static_cast<size_t>(index),
				static_cast<size_t>(tex.width) * static_cast<size_t>(tex.height) + kPaletteBytes, size_))
				throw std::runtime_error("model: texture data out of range");

			const uint8_t *pixels = Ptr(index);
			const uint8_t *palette = pixels + static_cast<size_t>(tex.width) * tex.height;

			QImage image(tex.width, tex.height, QImage::Format_ARGB32);
			const size_t pixelCount = static_cast<size_t>(tex.width) * tex.height;

			// Cut-out colour: palette index 255. The masked flag (0x40) always
			// means "key this index"; without it the parser has to recognise the
			// textures that lost the flag during conversion (see
			// ShouldKeyIndex255). A masked texture with no index-255 texels lost
			// the key itself in re-quantisation; RequantisedKeySlot looks for
			// where it moved.
			const bool masked = (tex.flags & 0x40) != 0;
			int keySlot = -1;
			Texture::Cutout cutout = Texture::Cutout::None;
			if (masked)
			{
				keySlot = 255;
				cutout = Texture::Cutout::MaskedIndex;
				size_t index255 = 0;
				for (size_t p = 0; p < pixelCount; ++p)
					if (pixels[p] == 255) ++index255;
				if (index255 == 0)
				{
					const int requantised = RequantisedKeySlot(pixels, palette,
						tex.width, tex.height);
					if (requantised >= 0)
					{
						keySlot = requantised;
						cutout = Texture::Cutout::InferredChroma;
					}
					else
						keySlot = -1;
				}
			}
			else if (ShouldKeyIndex255(tex.name,
				palette[255 * 3 + 0], palette[255 * 3 + 1], palette[255 * 3 + 2],
				pixels, tex.width, tex.height))
			{
				keySlot = 255;
				cutout = Texture::Cutout::InferredIndex;
			}
			tex.cutout = cutout;

			for (size_t p = 0; p < pixelCount; ++p)
			{
				const int entry = pixels[p];
				// MDL stores a "pixel index + 40" style palette index for most
				// entries; the palette lookup here matches the studio palette
				// semantics used by Half-Life tools. Bits 0-4 are the index.
				const uint8_t r = palette[entry * 3 + 0];
				const uint8_t g = palette[entry * 3 + 1];
				const uint8_t b = palette[entry * 3 + 2];
				uint32_t argb = 0xFF000000u | (uint32_t(r) << 16) |
					(uint32_t(g) << 8) | uint32_t(b);
				if (keySlot >= 0 && entry == keySlot)
					argb = 0x00000000u;
				reinterpret_cast<uint32_t *>(image.bits())[p] = argb;
			}

			if (keySlot >= 0)
				BleedCutoutColour(image);

			tex.image = std::move(image);
			textures_.push_back(std::move(tex));
		}
	}

	void StudioModel::TexCoordScale(const Mesh &mesh, const Texture *tex,
		float &uScale, float &vScale)
	{
		uScale = 1.0f;
		vScale = 1.0f;
		if (mesh.uvNormalized || tex == nullptr)
			return;
		if (tex->width > 0)
			uScale = 1.0f / static_cast<float>(tex->width);
		if (tex->height > 0)
			vScale = 1.0f / static_cast<float>(tex->height);
	}

	void StudioModel::SetTextureImage(int index, const QImage &image)
	{
		if (index < 0 || index >= static_cast<int>(textures_.size()) || image.isNull())
			return;

		Texture &tex = textures_[static_cast<size_t>(index)];
		// Same rule as for embedded textures (see ShouldKeyIndex255 and
		// RequantisedKeySlot). External 8-bit BMPs keep their indices when Qt
		// loads them as Indexed8, so apply it here before the image is
		// converted to RGB and the indices are lost.
		if (image.format() == QImage::Format_Indexed8)
		{
			const QList<QRgb> colors = image.colorTable();
			const int width = image.width();
			const int height = image.height();
			std::vector<uint8_t> indices(static_cast<size_t>(width) *
				static_cast<size_t>(height));
			for (int y = 0; y < height; ++y)
				std::memcpy(&indices[static_cast<size_t>(y) * static_cast<size_t>(width)],
					image.constScanLine(y), static_cast<size_t>(width));
			std::vector<uint8_t> palette(kPaletteBytes, 0);
			for (int c = 0; c < 256 && c < colors.size(); ++c)
			{
				palette[static_cast<size_t>(c) * 3 + 0] = static_cast<uint8_t>(qRed(colors[c]));
				palette[static_cast<size_t>(c) * 3 + 1] = static_cast<uint8_t>(qGreen(colors[c]));
				palette[static_cast<size_t>(c) * 3 + 2] = static_cast<uint8_t>(qBlue(colors[c]));
			}

			const QRgb keyColour = colors.size() > 255 ? colors[255] : 0xFF000000u;
			const bool masked = (tex.flags & 0x40) != 0;
			int keySlot = -1;
			Texture::Cutout cutout = Texture::Cutout::None;
			if (masked)
			{
				keySlot = 255;
				cutout = Texture::Cutout::MaskedIndex;
				size_t index255 = 0;
				for (uint8_t entry : indices)
					if (entry == 255) ++index255;
				if (index255 == 0)
				{
					const int requantised = RequantisedKeySlot(indices.data(),
						palette.data(), width, height);
					if (requantised >= 0)
					{
						keySlot = requantised;
						cutout = Texture::Cutout::InferredChroma;
					}
					else
						keySlot = -1;
				}
			}
			else if (ShouldKeyIndex255(tex.name,
				static_cast<uint8_t>(qRed(keyColour)),
				static_cast<uint8_t>(qGreen(keyColour)),
				static_cast<uint8_t>(qBlue(keyColour)),
				indices.data(), width, height))
			{
				keySlot = 255;
				cutout = Texture::Cutout::InferredIndex;
			}
			tex.cutout = cutout;

			QImage out(width, height, QImage::Format_ARGB32);
			for (int y = 0; y < height; ++y)
			{
				QRgb *dst = reinterpret_cast<QRgb *>(out.scanLine(y));
				for (int x = 0; x < width; ++x)
				{
					const int idx = indices[static_cast<size_t>(y) *
						static_cast<size_t>(width) + static_cast<size_t>(x)];
					dst[x] = (keySlot >= 0 && idx == keySlot)
						? 0x00000000u
						: (idx < colors.size() ? (colors[idx] | 0xFF000000u) : 0xFF000000u);
				}
			}
			if (keySlot >= 0)
				BleedCutoutColour(out);
			tex.image = std::move(out);
		}
		else
		{
			tex.cutout = Texture::Cutout::None;
			tex.image = image.convertToFormat(QImage::Format_ARGB32);
		}
		tex.width = tex.image.width();
		tex.height = tex.image.height();
	}

	int StudioModel::EnvMapTokenFromTextureName(const std::string &name)
	{
		const char *pszName = name.c_str();
		const char *token = nullptr;
		if (pszName[0] == '@')
			token = pszName;
		else if (pszName[0] != '\0' && pszName[1] != '\0' && pszName[2] != '\0' && pszName[3] == '@')
			token = pszName + 3;
		if (!token || token[1] == '\0' || token[2] == '\0' || token[3] == '\0')
			return -1;
		if (token[1] == '0' && token[2] == '0' && token[3] == 'a')
			return 0;
		const int id = 10 * token[2] + token[3] - (10 * '0' + '0');
		return (id < 0 || id > 99) ? -1 : id;
	}

	int StudioModel::EnvMapTokenFromAnywhere(const std::string &name)
	{
		const size_t at = name.find('@');
		if (at == std::string::npos || name.size() - at <= 4)
			return -1;
		const char c2 = name[at + 2];
		const char c3 = name[at + 3];
		if (c2 < '0' || c2 > '9' || c3 < '0' || c3 > '9')
			return -1;
		return 10 * (c2 - '0') + (c3 - '0');
	}

	void StudioModel::SetTexturePaintMaterial(int index, const std::string &paintFileName)
	{
		if (index < 0 || index >= static_cast<int>(textures_.size()))
			return;
		Texture &tex = textures_[static_cast<size_t>(index)];
		// The environment map belongs to the paint image: its "@NN" token,
		// or none (the paint replaces the model texture's own env map).
		tex.envMapToken = EnvMapTokenFromAnywhere(paintFileName);
		// A "$" anywhere in the paint name replaces the model texture state;
		// otherwise the model texture's own "$" state stays.
		tex.paintHasNameState = false;
		tex.paintBlend = TextureBlendMode::None;
		tex.paintDepthWrite = true;
		bool fullbright = false, twoSided = false;
		TextureBlendMode blendMode = TextureBlendMode::None;
		bool depthWrite = true;
		if (DecodeDollarTextureStateAnywhere(paintFileName.c_str(), fullbright, twoSided,
			&blendMode, &depthWrite))
		{
			tex.fullbright = fullbright;
			tex.twoSided = twoSided;
			tex.paintHasNameState = true;
			tex.paintBlend = blendMode;
			tex.paintDepthWrite = depthWrite;
		}
	}

	void StudioModel::SetTexture(int index, const Texture &texture)
	{
		if (index < 0 || index >= static_cast<int>(textures_.size()))
			return;
		textures_[static_cast<size_t>(index)] = texture;
	}

	void StudioModel::ImportTexturesFrom(const StudioModel &other)
	{
		if (other.textures_.empty())
			return;

		textures_.clear();
		for (const Texture &tex : other.textures_)
		{
			Texture copy;
			copy.name = tex.name;
			copy.envMapToken = EnvMapTokenFromTextureName(copy.name);
			DecodeDollarTextureState(copy.name.c_str(), copy.fullbright, copy.twoSided);
			copy.flags = tex.flags;
			copy.cutout = tex.cutout;
			copy.width = tex.width;
			copy.height = tex.height;
			copy.image = tex.image.isNull()
				? QImage()
				: tex.image.convertToFormat(QImage::Format_ARGB32);
			textures_.push_back(std::move(copy));
		}
	}

	void StudioModel::ParseSkins(const Header &h)
	{
		skinRefs_.clear();
		skinFamilyCount_ = h.numSkinFamilies;
		if (h.numSkinRef <= 0 || h.numSkinFamilies <= 0 || h.skinIndex <= 0)
			return;

		// The skin table is numSkinFamilies rows of numSkinRef shorts:
		// short index[skinfamilies][skinref] (see HLAM's StudioModelFileFormat
		// and ConvertSkinFamiliesToEditable). Every row must be read -- with
		// only the first row, any family > 0 indexes into the wrong row or
		// past the end, so Skin 1 renders the wrong/missing textures.
		const size_t count = static_cast<size_t>(h.numSkinRef) * h.numSkinFamilies;
		if (!InRange(static_cast<size_t>(h.skinIndex), count * sizeof(int16_t), size_))
			throw std::runtime_error("model: skin table out of range");

		skinRefs_.reserve(count);
		for (size_t i = 0; i < count; ++i)
		{
			int16_t ref;
			std::memcpy(&ref, base_ + h.skinIndex + i * sizeof(int16_t), sizeof(ref));
			skinRefs_.push_back(ref);
		}
	}

	void StudioModel::ParseBodyParts(const Header &h)
	{
		bodyParts_.clear();
		if (h.numBodyParts <= 0 || h.bodyPartIndex <= 0)
			return;

		const size_t stride = kMaxBodyPartName + 4 + 4 + 4;  // name, nummodels, base, modelindex
		if (!InRange(static_cast<size_t>(h.bodyPartIndex),
			stride * static_cast<size_t>(h.numBodyParts), size_))
			throw std::runtime_error("model: bodypart table out of range");

		// Precompute bone rest matrices in world space from the bone's own
		// euler position/rotation, matching LocalBoneMatrix in ApplyFrame so
		// the default pose reproduces exactly.
		// A model without bones still needs one identity matrix: vertices
		// fall back to bone 0 below and must not index an empty vector.
		std::vector<std::array<float, 16>> boneMatrices(
			std::max<size_t>(bones_.size(), 1),
			std::array<float, 16>{ 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 });
		for (size_t i = 0; i < bones_.size(); ++i)
		{
			const Bone &bone = bones_[i];
			const Vec3 &r = bone.rotation;
			const float cx = std::cos(r.x), sx = std::sin(r.x);
			const float cy = std::cos(r.y), sy = std::sin(r.y);
			const float cz = std::cos(r.z), sz = std::sin(r.z);
			std::array<float, 16> l = {
				cy * cz, cy * sz, -sy, 0.0f,
				sx * sy * cz - cx * sz, sx * sy * sz + cx * cz, sx * cy, 0.0f,
				cx * sy * cz + sx * sz, cx * sy * sz - sx * cz, cx * cy, 0.0f,
				bone.position.x, bone.position.y, bone.position.z, 1.0f,
			};
			if (bone.parent >= 0 && bone.parent < static_cast<int>(bones_.size()))
			{
				const auto &p = boneMatrices[static_cast<size_t>(bone.parent)];
				// world[child] = local[child] * world[parent], matching ApplyAnimation.
				std::array<float, 16> out{};
				for (int r = 0; r < 4; ++r)
					for (int c = 0; c < 4; ++c)
						out[r * 4 + c] = l[r * 4 + 0] * p[0 * 4 + c] +
							l[r * 4 + 1] * p[1 * 4 + c] +
							l[r * 4 + 2] * p[2 * 4 + c] +
							l[r * 4 + 3] * p[3 * 4 + c];
				boneMatrices[i] = out;
			}
			else
			{
				boneMatrices[i] = l;
			}
		}

		auto transform = [&](const Vec3 &v, const std::array<float, 16> &m) -> Vec3
		{
			return {
				m[0] * v.x + m[4] * v.y + m[8] * v.z + m[12],
				m[1] * v.x + m[5] * v.y + m[9] * v.z + m[13],
				m[2] * v.x + m[6] * v.y + m[10] * v.z + m[14],
			};
		};

		// For normals: rotation only, no translation (same reasoning as
		// TransformDirection below, used by ApplyFrame for animated poses).
		auto transformDirection = [&](const Vec3 &v, const std::array<float, 16> &m) -> Vec3
		{
			return {
				m[0] * v.x + m[4] * v.y + m[8] * v.z,
				m[1] * v.x + m[5] * v.y + m[9] * v.z,
				m[2] * v.x + m[6] * v.y + m[10] * v.z,
			};
		};

		for (int bp = 0; bp < h.numBodyParts; ++bp)
		{
			const int off = h.bodyPartIndex + bp * static_cast<int>(stride);
			BodyPart part;
			part.name = ReadFixedString(Ptr(off), kMaxBodyPartName);
			const int numModels = Int(off + kMaxBodyPartName);
			part.base = std::max(Int(off + kMaxBodyPartName + 4), 1);
			const int modelIndex = Int(off + kMaxBodyPartName + 8);

			if (numModels <= 0 || modelIndex <= 0)
			{
				bodyParts_.push_back(std::move(part));
				continue;
			}

			const size_t modelStride = kMaxSubModelName + 12 * 4;
			if (!InRange(static_cast<size_t>(modelIndex),
				modelStride * static_cast<size_t>(numModels), size_))
				throw std::runtime_error("model: submodel table out of range");

			for (int mi = 0; mi < numModels; ++mi)
			{
				const int moff = modelIndex + mi * static_cast<int>(modelStride);
				SubModel sub;
				sub.name = ReadFixedString(Ptr(moff), kMaxSubModelName);
				sub.radius = Float(moff + 68);
				const int numMesh = Int(moff + 72);
				const int meshIndex = Int(moff + 76);
				const int numVerts = Int(moff + 80);
				const int vertInfoIndex = Int(moff + 84);
				const int vertIndex = Int(moff + 88);
				const int numNorms = Int(moff + 92);
				const int normInfoIndex = Int(moff + 96);
				const int normIndex = Int(moff + 100);

				// Read raw verts + per-vert bone, raw norms + per-norm bone.
				std::vector<Vec3> rawVerts;
				std::vector<int> vertBones;
				if (numVerts > 0 && vertIndex > 0)
				{
					if (!InRange(static_cast<size_t>(vertIndex),
						static_cast<size_t>(numVerts) * 12, size_))
						throw std::runtime_error("model: vertex array out of range");
					for (int i = 0; i < numVerts; ++i)
					{
						const int v = vertIndex + i * 12;
						rawVerts.push_back({ Float(v), Float(v + 4), Float(v + 8) });
					}
				}
				if (numVerts > 0 && vertInfoIndex > 0)
				{
					if (!InRange(static_cast<size_t>(vertInfoIndex),
						static_cast<size_t>(numVerts), size_))
						throw std::runtime_error("model: vertinfo out of range");
					for (int i = 0; i < numVerts; ++i)
						vertBones.push_back(base_[vertInfoIndex + i]);
				}

				std::vector<Vec3> rawNorms;
				std::vector<int> normBones;
				if (numNorms > 0 && normIndex > 0)
				{
					if (!InRange(static_cast<size_t>(normIndex),
						static_cast<size_t>(numNorms) * 12, size_))
						throw std::runtime_error("model: normal array out of range");
					for (int i = 0; i < numNorms; ++i)
					{
						const int n = normIndex + i * 12;
						rawNorms.push_back({ Float(n), Float(n + 4), Float(n + 8) });
					}
				}
				if (numNorms > 0 && normInfoIndex > 0)
				{
					if (!InRange(static_cast<size_t>(normInfoIndex),
						static_cast<size_t>(numNorms), size_))
						throw std::runtime_error("model: norminfo out of range");
					for (int i = 0; i < numNorms; ++i)
						normBones.push_back(base_[normInfoIndex + i]);
				}

				// Keep raw (model-space) verts/norms + bone assignment so the
				// model can be re-skinned into animated poses later.
				sub.rawVerts = rawVerts;
				sub.vertBones = vertBones;
				sub.rawNorms = rawNorms;
				sub.normBones = normBones;
				std::vector<Vec3> verts(rawVerts.size());
				for (size_t i = 0; i < rawVerts.size(); ++i)
				{
					const int bi = (i < vertBones.size() && vertBones[i] >= 0 &&
						vertBones[i] < static_cast<int>(boneMatrices.size()))
						? vertBones[i] : 0;
					verts[i] = transform(rawVerts[i], boneMatrices[static_cast<size_t>(bi)]);
				}
				std::vector<Vec3> norms(rawNorms.size());
				for (size_t i = 0; i < rawNorms.size(); ++i)
				{
					const int bi = (i < normBones.size() && normBones[i] >= 0 &&
						normBones[i] < static_cast<int>(boneMatrices.size()))
						? normBones[i] : 0;
					norms[i] = transformDirection(rawNorms[i], boneMatrices[static_cast<size_t>(bi)]);
				}
				// No normal table at all: keep the triangles with an up
				// normal instead of dropping the whole submodel.
				if (norms.empty())
					norms.push_back({ 0.0f, 0.0f, 1.0f });

				// Meshes.
				if (numMesh > 0 && meshIndex > 0)
				{
					const size_t meshStride = 4 * 5;  // numtris, triindex, skinref, numnorms, normindex
					if (!InRange(static_cast<size_t>(meshIndex),
						meshStride * static_cast<size_t>(numMesh), size_))
						throw std::runtime_error("model: mesh table out of range");

					for (int mi2 = 0; mi2 < numMesh; ++mi2)
					{
						const int moff2 = meshIndex + mi2 * static_cast<int>(meshStride);
						Mesh mesh;
						mesh.skinref = Int(moff2 + 8);
						const int triIndex = Int(moff2 + 4);
						if (triIndex <= 0)
						{
							sub.meshes.push_back(std::move(mesh));
							continue;
						}
						// Triangle commands: [n][4*n shorts][next n]... n>0 strip, n<0 fan.
						size_t cmdOff = static_cast<size_t>(triIndex);
						while (true)
						{
							int16_t count;
							if (!InRange(cmdOff, sizeof(int16_t), size_))
								break;
							std::memcpy(&count, base_ + cmdOff, sizeof(count));
							cmdOff += sizeof(int16_t);
							if (count == 0)
								break;
							const int n = count > 0 ? count : -count;
							if (n < 3)
							{
								cmdOff += static_cast<size_t>(n) * 8;
								continue;
							}
							if (!InRange(cmdOff, static_cast<size_t>(n) * 8, size_))
								break;

							std::vector<VertRef> vertsInStrip;
							vertsInStrip.reserve(static_cast<size_t>(n));
							for (int i = 0; i < n; ++i)
							{
								int16_t v, norm, s, t;
								std::memcpy(&v, base_ + cmdOff, sizeof(v));
								std::memcpy(&norm, base_ + cmdOff + 2, sizeof(norm));
								std::memcpy(&s, base_ + cmdOff + 4, sizeof(s));
								std::memcpy(&t, base_ + cmdOff + 6, sizeof(t));
								cmdOff += 8;
								// Widen before comparing: casting a large
								// vertex count down to int16_t wraps negative
								// and would discard every triangle past 32767
								// vertices.
								if (v < 0 || static_cast<size_t>(v) >= verts.size())
									continue;
								// An out-of-range normal falls back to slot 0,
								// or -1 when the submodel has no normals at
								// all (makeTri skips those triangles: indexing
								// norms[0] of an empty array would read
								// unowned memory).
								if (norm < 0 || static_cast<size_t>(norm) >= norms.size())
									norm = norms.empty() ? -1 : 0;
								vertsInStrip.push_back({ v, norm, static_cast<float>(s), static_cast<float>(t) });
							}

							auto makeTri = [&](const VertRef &a, const VertRef &b, const VertRef &c)
							{
								if (a.vert < 0 || static_cast<size_t>(a.vert) >= verts.size() ||
									b.vert < 0 || static_cast<size_t>(b.vert) >= verts.size() ||
									c.vert < 0 || static_cast<size_t>(c.vert) >= verts.size() ||
									a.norm < 0 || static_cast<size_t>(a.norm) >= norms.size() ||
									b.norm < 0 || static_cast<size_t>(b.norm) >= norms.size() ||
									c.norm < 0 || static_cast<size_t>(c.norm) >= norms.size())
									return;  // Corrupt strip: skip, don't index blindly.
								Triangle tri;
								tri.a = verts[static_cast<size_t>(a.vert)];
								tri.b = verts[static_cast<size_t>(b.vert)];
								tri.c = verts[static_cast<size_t>(c.vert)];
								tri.na = norms[static_cast<size_t>(a.norm)];
								tri.nb = norms[static_cast<size_t>(b.norm)];
								tri.nc = norms[static_cast<size_t>(c.norm)];
								tri.sa = a.s; tri.ta = a.t;
								tri.sb = b.s; tri.tb = b.t;
								tri.sc = c.s; tri.tc = c.t;
								tri.texture = mesh.skinref;
								tri.vertA = a.vert;
								tri.vertB = b.vert;
								tri.vertC = c.vert;
								tri.normA = a.norm;
								tri.normB = b.norm;
								tri.normC = c.norm;
								// Widen before comparing (same int16_t wrap
								// issue as above); missing tables give -1,
								// which ApplyFrame treats as "keep rest pose".
								const auto boneFor = [&](int vert) -> int
								{
									if (vert < 0 ||
										static_cast<size_t>(vert) >= vertBones.size())
										return -1;
									return vertBones[static_cast<size_t>(vert)];
								};
								const auto normBoneFor = [&](int norm) -> int
								{
									if (norm < 0 ||
										static_cast<size_t>(norm) >= normBones.size())
										return -1;
									return normBones[static_cast<size_t>(norm)];
								};
								tri.boneA = boneFor(a.vert);
								tri.boneB = boneFor(b.vert);
								tri.boneC = boneFor(c.vert);
								tri.normBoneA = normBoneFor(a.norm);
								tri.normBoneB = normBoneFor(b.norm);
								tri.normBoneC = normBoneFor(c.norm);
								mesh.triangles.push_back(tri);
							};

							if (count > 0)
							{
								// triangle strip
								for (int i = 0; i + 2 < static_cast<int>(vertsInStrip.size()); ++i)
								{
									if (i % 2 == 0)
										makeTri(vertsInStrip[i], vertsInStrip[i + 1], vertsInStrip[i + 2]);
									else
										makeTri(vertsInStrip[i + 1], vertsInStrip[i], vertsInStrip[i + 2]);
								}
							}
							else
							{
								// triangle fan
								for (int i = 1; i + 1 < static_cast<int>(vertsInStrip.size()); ++i)
									makeTri(vertsInStrip[0], vertsInStrip[i], vertsInStrip[i + 1]);
							}
						}
						(void)stride;
						sub.meshes.push_back(std::move(mesh));
					}
				}

				part.models.push_back(std::move(sub));
			}

			bodyParts_.push_back(std::move(part));
		}
	}

	namespace
	{
		constexpr size_t kEventStride = 76;       // frame, event, type, options[64]
		constexpr int kMaxEventsPerSequence = 1024;

		// Events at `offset` of `data`; an implausible table yields none.
		std::vector<StudioModel::Event> ReadEvents(const uint8_t *data, size_t size,
			std::int64_t offset, int count)
		{
			std::vector<StudioModel::Event> events;
			if (data == nullptr || count <= 0 || count > kMaxEventsPerSequence || offset <= 0 ||
				!InRange(static_cast<size_t>(offset), kEventStride * static_cast<size_t>(count), size))
				return events;
			events.reserve(static_cast<size_t>(count));
			for (int i = 0; i < count; ++i)
			{
				const uint8_t *p = data + offset + i * kEventStride;
				StudioModel::Event event;
				int32_t value;
				std::memcpy(&value, p, sizeof(value));
				event.frame = value;
				std::memcpy(&value, p + 4, sizeof(value));
				event.event = value;
				event.options = ReadFixedString(p + 12, 64);
				events.push_back(std::move(event));
			}
			return events;
		}
	}

	void StudioModel::ParseAttachments()
	{
		constexpr int kOffNumAttachments = 212;
		constexpr int kOffAttachmentIndex = 216;
		constexpr size_t kAttachmentStride = 88;  // name[32], type, bone, org, vectors[3]

		attachments_.clear();
		const int count = Int(kOffNumAttachments);
		const int index = Int(kOffAttachmentIndex);
		if (count <= 0 || count > 512 || index <= 0 ||
			!InRange(static_cast<size_t>(index), kAttachmentStride * static_cast<size_t>(count), size_))
			return;
		for (int i = 0; i < count; ++i)
		{
			const int off = index + i * static_cast<int>(kAttachmentStride);
			Attachment attachment;
			attachment.bone = Int(off + 36);
			attachment.origin = { Float(off + 40), Float(off + 44), Float(off + 48) };
			attachments_.push_back(attachment);
		}
	}

	void StudioModel::ParseSequences(const Header &h)
	{
		sequences_.clear();
		decodedSequences_.clear();
		if (h.numSeq <= 0 || h.seqIndex <= 0)
			return;

		// mstudioseqdesc_t is 176 bytes:
		// label[32] @0, fps @32, flags @36, activity @40, actweight @44,
		// numevents @48, eventindex @52, numframes @56, numpivots @60,
		// pivotindex @64, motiontype @68, motionbone @72, linearmovement @76,
		// automoveposindex @88, automoveangleindex @92, bbmin @96, bbmax @108,
		// numblends @120, animindex @124, ...
		constexpr size_t kSeqDescStride = 176;
		if (!InRange(static_cast<size_t>(h.seqIndex),
			kSeqDescStride * static_cast<size_t>(h.numSeq), size_))
			throw std::runtime_error("model: sequence table out of range");

		for (int i = 0; i < h.numSeq; ++i)
		{
			const int off = h.seqIndex + i * static_cast<int>(kSeqDescStride);
			Sequence seq;
			seq.label = ReadFixedString(Ptr(off), kMaxSequenceLabel);
			seq.fps = Float(off + 32);
			seq.numframes = Int(off + 56);
			seq.numblends = std::max(Int(off + 120), 0);
			seq.animindex = Int(off + 124);
			seq.motiontype = Int(off + 68);
			seq.motionbone = Int(off + 72);
			seq.flags = Int(off + 36);
			seq.events = ReadEvents(base_, size_, Int(off + 52), Int(off + 48));
			sequences_.push_back(std::move(seq));
		}

		// Decode each sequence's animation keyframes into usable form. The
		// record stride is detected per sequence (see DetectAnimStride): the
		// 2026 files mix 24-byte and 12-byte records, all older ones use 12.
		decodedSequences_.resize(sequences_.size());
		for (size_t i = 0; i < sequences_.size(); ++i)
		{
			Sequence &seq = sequences_[i];
			if (base_ != nullptr && seq.numblends > 0 && seq.numframes > 0 &&
				seq.animindex > 0 && !bones_.empty())
			{
				const size_t stride = DetectAnimStride(base_, size_,
					static_cast<size_t>(seq.animindex), seq.numblends,
					seq.numframes, bones_.size(), (seq.flags & 2) != 0);
				if (stride != 0)
					seq.animStride = static_cast<int>(stride);
			}
			DecodeSequenceAnimation(i, base_, size_, 0);
		}
	}

	void StudioModel::DecodeSequenceAnimation(size_t sequenceIndex, const uint8_t *data,
		size_t size, std::int64_t bias)
	{
		DecodedSequence &decoded = decodedSequences_[sequenceIndex];
		const Sequence &seq = sequences_[sequenceIndex];
		if (seq.numblends <= 0 || seq.numframes <= 0 || bones_.empty() ||
			seq.animindex <= 0 || data == nullptr)
			return;

		// animindex is an address in the original model; `bias` maps it onto
		// `data` (0 when `data` is the .mdl itself).
		const std::int64_t localAnimIndex = static_cast<std::int64_t>(seq.animindex) - bias;
		if (localAnimIndex < 0)
			return;

		// mstudioanim_t: six stream offsets, ordered [blend][bone]. 12 bytes
		// (uint16) normally, 24 bytes (uint32) in the 2026 files; see
		// Sequence::animStride.
		const size_t animStride =
			seq.animStride == static_cast<int>(kAnimStrideLong)
				? kAnimStrideLong
				: kAnimStrideShort;
		const size_t totalAnims =
			static_cast<size_t>(seq.numblends) * bones_.size();
		if (!InRange(static_cast<size_t>(localAnimIndex),
			animStride * totalAnims, size))
			return;

		decoded.blends.resize(static_cast<size_t>(seq.numblends));
		for (int blend = 0; blend < seq.numblends; ++blend)
		{
			std::vector<BoneAnim> &blendAnims =
				decoded.blends[static_cast<size_t>(blend)];
			blendAnims.resize(bones_.size());
			for (size_t bone = 0; bone < bones_.size(); ++bone)
			{
				const size_t record = static_cast<size_t>(localAnimIndex) +
					(static_cast<size_t>(blend) * bones_.size() + bone) * animStride;

				BoneAnim &boneAnim = blendAnims[bone];
				for (int axis = 0; axis < 6; ++axis)
				{
					const std::uint32_t offset = AnimRecordOffset(
						data, record, animStride, static_cast<size_t>(axis));
					if (offset == 0)
						continue;

					// The stream is relative to this mstudioanim_t record.
					const size_t streamStart = record + offset;
					if (streamStart >= size)
						continue;  // No bytes available: static base pose.
					// Walk the RLE span headers until numframes is covered.
					size_t pos = streamStart;
					int covered = 0;
					while (covered < seq.numframes && pos < size)
					{
						if (!InRange(pos, 2, size))
							break;
						const std::uint8_t valid = data[pos];
						const std::uint8_t total = data[pos + 1];
						if (total == 0)
							break;  // malformed
						covered += total;
						pos += 2 + static_cast<size_t>(valid) * 2;
						if (!InRange(pos, 0, size))
						{
							// Span claims bytes past EOF: keep only what is
							// actually there instead of reading past the file.
							pos = size;
							break;
						}
					}

					AnimChannel &channel = boneAnim.channels[static_cast<size_t>(axis)];
					const size_t count = (pos - streamStart) / 2;
					channel.resize(count);
					for (size_t k = 0; k < count; ++k)
					{
						std::int16_t value;
						std::memcpy(&value, data + streamStart + k * 2, sizeof(value));
						channel[k] = value;
					}
				}
			}
		}
	}

	int StudioModel::AppendExternalSequences(const std::vector<uint8_t> &seqData, int groupNumber)
	{
		// Same bone layout as the model the file belongs to, so without
		// bones there is nothing the animations could drive.
		if (!valid_ || bones_.empty())
			return 0;

		constexpr size_t kSeqDescStride = 176;  // mstudioseqdesc_t, see ParseSequences
		constexpr size_t kFileHeaderBytes = 8;  // int32 numseq, int32 seqdescOffset
		constexpr int kMaxSequencesPerFile = 4096;
		// Fallback only (see the detection after decoding): files from this
		// group on normally use radians * 10240 instead of the .mdl's per-bone
		// scale.
		constexpr int kFirstUniformScaleGroup = 3;

		const uint8_t *data = seqData.data();
		const size_t size = seqData.size();
		if (size < kFileHeaderBytes + kSeqDescStride)
			throw std::runtime_error("seq: file too small");

		const auto readInt = [&](size_t offset) -> int32_t
		{
			int32_t value;
			std::memcpy(&value, data + offset, sizeof(value));
			return value;
		};
		const auto readFloat = [&](size_t offset) -> float
		{
			float value;
			std::memcpy(&value, data + offset, sizeof(value));
			return value;
		};

		const int32_t count = readInt(0);
		const int32_t tableOffset = readInt(4);
		if (count <= 0 || count > kMaxSequencesPerFile ||
			tableOffset < static_cast<int32_t>(kFileHeaderBytes) ||
			!InRange(static_cast<size_t>(tableOffset),
				kSeqDescStride * static_cast<size_t>(count), size))
			throw std::runtime_error("seq: bad header or sequence table out of range");

		// Parse everything first so a malformed file leaves the model untouched.
		std::vector<Sequence> parsed;
		parsed.reserve(static_cast<size_t>(count));
		// Lowest address any sequence data (events, pivots, animations) refers
		// to. That data starts right after the 8-byte file header, which
		// anchors the pointer -> file offset translation.
		std::int64_t lowestPointer = std::numeric_limits<std::int64_t>::max();
		const auto noteStart = [&](int count_, int index)
		{
			if (count_ > 0 && index > 0)
				lowestPointer = std::min<std::int64_t>(lowestPointer, index);
		};
		for (int32_t i = 0; i < count; ++i)
		{
			const size_t off = static_cast<size_t>(tableOffset) + static_cast<size_t>(i) * kSeqDescStride;
			Sequence seq;
			seq.label = ReadFixedString(data + off, kMaxSequenceLabel);
			seq.fps = readFloat(off + 32);
			seq.numframes = readInt(off + 56);
			seq.numblends = std::max(readInt(off + 120), 0);
			seq.animindex = readInt(off + 124);
			seq.motiontype = readInt(off + 68);
			seq.motionbone = readInt(off + 72);
			seq.flags = readInt(off + 36);
			seq.externalGroup = groupNumber;
			// Provisional guess; replaced below by looking at the data itself.
			seq.uniformRotationScale = groupNumber >= kFirstUniformScaleGroup;

			noteStart(readInt(off + 48), readInt(off + 52));  // numevents, eventindex
			noteStart(readInt(off + 60), readInt(off + 64));  // numpivots, pivotindex
			noteStart(seq.numblends, seq.animindex);
			parsed.push_back(std::move(seq));
		}

		const std::int64_t bias =
			lowestPointer == std::numeric_limits<std::int64_t>::max()
				? 0
				: lowestPointer - static_cast<std::int64_t>(kFileHeaderBytes);

		// The animation values of a sequence follow its record table
		// (numblends * numbones * record bytes) directly. The record is 12
		// bytes (six uint16 offsets) in every pre-2026 file, but the 2026
		// update mixes 24-byte records (six uint32 offsets) into files whose
		// other sequences stay classic, so the stride is detected per
		// sequence. If nothing in the file validates, it was made for a
		// different skeleton -- e.g. "foo1.seq" of a model "foo1.mdl" sitting
		// next to "foo.mdl" -- and applying it would tear the model apart.
		bool sawUnmatched = false;  // animated sequence whose layout fails
		bool anyMatched = false;
		size_t fileStride = kAnimStrideShort;
		std::vector<size_t> unresolvedStride;
		for (size_t i = 0; i < parsed.size(); ++i)
		{
			Sequence &seq = parsed[i];
			if (seq.numblends <= 0 || seq.numframes <= 0 || seq.animindex <= 0)
				continue;
			const std::int64_t local = static_cast<std::int64_t>(seq.animindex) - bias;
			if (local < static_cast<std::int64_t>(kFileHeaderBytes))
			{
				unresolvedStride.push_back(i);
				sawUnmatched = true;
				continue;
			}
			const size_t stride = DetectAnimStride(data, size,
				static_cast<size_t>(local), seq.numblends, seq.numframes,
				bones_.size(), (seq.flags & 2) != 0);
			if (stride == 0)
			{
				unresolvedStride.push_back(i);
				sawUnmatched = true;
				continue;
			}
			seq.animStride = static_cast<int>(stride);
			// A static sequence fits any skeleton; only one that actually
			// stores streams can confirm that the file belongs to this model.
			if (!AnimTableHasStreams(data, size, static_cast<size_t>(local),
				seq.numblends, bones_.size(), stride))
				continue;
			if (!anyMatched)
				fileStride = stride;
			anyMatched = true;
		}
		if (sawUnmatched && !anyMatched)
			throw std::runtime_error(
				"seq: animation layout does not match this model's skeleton");
		// Sequences whose layout could not be confirmed keep the file's
		// layout: it is the closest guess and decodes at worst as before.
		for (const size_t i : unresolvedStride)
			parsed[i].animStride = static_cast<int>(fileStride);

		for (size_t i = 0; i < parsed.size(); ++i)
		{
			const size_t off = static_cast<size_t>(tableOffset) + i * kSeqDescStride;
			const std::int64_t events = static_cast<std::int64_t>(readInt(off + 52)) - bias;
			if (events >= static_cast<std::int64_t>(kFileHeaderBytes))
				parsed[i].events = ReadEvents(data, size, events, readInt(off + 48));
		}

		const size_t firstNew = sequences_.size();
		decodedSequences_.resize(sequences_.size());
		for (auto &seq : parsed)
			sequences_.push_back(std::move(seq));
		decodedSequences_.resize(sequences_.size());
		for (size_t i = firstNew; i < sequences_.size(); ++i)
			DecodeSequenceAnimation(i, data, size, bias);

		// Which rotation encoding does this file use? Two exist:
		//  * the .mdl's per-bone-axis scale (mstudiobone_t::scale[3..5]): the
		//    compiler normalises every axis so that its largest value reaches
		//    +-32767, and
		//  * radians * 10240 for every bone and axis (the delta from the rest
		//    angle, wrapped to +-pi, so values never exceed pi * 10240 =
		//    32170).
		// The two ranges do not overlap, so the largest rotation value in the
		// file decides it: all 316 .mdl-scaled files of the checked corpora
		// reach 32760..32768, while all 902 radians * 10240 files stay within
		// +-32169. Neither the group number (a group-2 file such as the -shop
		// "shop_violin_*" poses is already radians * 10240) nor a comparison
		// with 32767 * scale[axis] is reliable: the .mdl's scales describe
		// its own compiled animations, and separately exported .seq files may
		// legitimately exceed them, so that test misread about half of the
		// nar-archive models whose animations come from a different compile.
		{
			constexpr int kBeyondUniformRange = 32200;  // pi * 10240 = 32170
			constexpr size_t kMinChannels = 20;         // fewer: not enough evidence
			int maxAbs = 0;
			size_t channels = 0;
			for (size_t i = firstNew; i < sequences_.size(); ++i)
				for (const auto &blend : decodedSequences_[i].blends)
					for (size_t bone = 0; bone < blend.size() && bone < bones_.size(); ++bone)
						for (size_t axis = 3; axis < 6; ++axis)
						{
							const AnimChannel &ch = blend[bone].channels[axis];
							size_t pos = 0;
							int peak = 0;
							while (pos < ch.size())
							{
								const size_t valid = static_cast<size_t>(ch[pos]) & 0xFF;
								for (size_t k = 1; k <= valid && pos + k < ch.size(); ++k)
									peak = std::max(peak, std::abs(static_cast<int>(ch[pos + k])));
								pos += 1 + valid;
							}
							if (peak == 0)
								continue;
							maxAbs = std::max(maxAbs, peak);
							++channels;
						}
			bool uniform = groupNumber >= kFirstUniformScaleGroup;  // too little data
			if (maxAbs > kBeyondUniformRange)
				uniform = false;
			else if (channels >= kMinChannels)
				uniform = true;
			for (size_t i = firstNew; i < sequences_.size(); ++i)
				sequences_[i].uniformRotationScale = uniform;

			// Some shop scenes stack a second, unrelated skeleton into the
			// same .mdl (the shopkeeper plus a passer-by). Those files are
			// radians * 10240 as a whole, but the spare skeleton's static
			// channels are only meaningful with the .mdl's own scales: read as
			// radians, every limb turns by ~pi and the figure folds into a
			// shapeless mass (criss-shop: the second character below the
			// scene). Spot such a branch and keep the .mdl scales there while
			// the main skeleton still uses radians * 10240.
			if (uniform)
			{
				constexpr float kImpossibleAngle = 2.5f;  // ~143 deg in radians
				constexpr float kSaneAngle = 0.9f;        // ~52 deg in radians
				std::vector<std::uint8_t> mark(bones_.size(), 0);
				for (size_t s = firstNew; s < sequences_.size(); ++s)
				{
					if (decodedSequences_[s].blends.empty())
						continue;
					const std::vector<BoneAnim> &blend =
						decodedSequences_[s].blends.front();
					std::fill(mark.begin(), mark.end(), std::uint8_t{ 0 });
					bool any = false;
					for (size_t b = 0; b < blend.size() && b < bones_.size(); ++b)
					{
						const float rest[3] = {
							bones_[b].rotation.x, bones_[b].rotation.y,
							bones_[b].rotation.z };
						bool hasData = false;
						bool constant = true;
						float uniformMax = 0.0f;
						float mdlMax = 0.0f;
						for (size_t axis = 3; axis < 6; ++axis)
						{
							const AnimChannel &ch = blend[b].channels[axis];
							size_t pos = 0;
							int value = 0;
							bool haveValue = false;
							while (pos < ch.size())
							{
								const size_t valid =
									static_cast<size_t>(ch[pos]) & 0xFF;
								for (size_t k = 1; k <= valid && pos + k < ch.size(); ++k)
								{
									const int v = static_cast<int>(ch[pos + k]);
									if (!haveValue)
									{
										value = v;
										haveValue = true;
									}
									else if (v != value)
									{
										constant = false;
									}
								}
								pos += 1 + valid;
							}
							if (!haveValue)
								continue;
							if (value != 0)
								hasData = true;
							uniformMax = std::max(uniformMax,
								std::abs(rest[axis - 3] +
									static_cast<float>(value) / 10240.0f));
							mdlMax = std::max(mdlMax,
								std::abs(rest[axis - 3] +
									static_cast<float>(value) * bones_[b].scale[axis]));
						}
						if (!hasData || !constant)
							continue;
						if (uniformMax >= kImpossibleAngle && mdlMax <= kSaneAngle &&
							uniformMax > 2.5f * mdlMax)
						{
							mark[b] = 1;
							any = true;
						}
					}
					if (!any)
						continue;
					// The whole branch shares one rig: switching only the bone
					// that tripped the check would leave the trunk twisted.
					for (bool changed = true; changed;)
					{
						changed = false;
						for (size_t b = 0; b < bones_.size(); ++b)
						{
							const int parent = bones_[b].parent;
							if (mark[b] || parent < 0 ||
								!mark[static_cast<size_t>(parent)])
								continue;
							mark[b] = 1;
							changed = true;
						}
					}
					sequences_[s].mdlScaledBones = mark;
				}
			}
		}

		return static_cast<int>(parsed.size());
	}

	namespace
	{
		struct Matrix4
		{
			float m[16]{};  // column-major
		};

		struct Quaternion
		{
			float w = 1.0f, x = 0.0f, y = 0.0f, z = 0.0f;
		};

		// Local transform of one bone: translation + rotation.
		struct BonePose
		{
			StudioModel::Vec3 pos;
			Quaternion q;
		};

		Quaternion QuaternionFromEuler(const StudioModel::Vec3 &rot)
		{
			const float sx = std::sin(rot.x * 0.5f), cx = std::cos(rot.x * 0.5f);
			const float sy = std::sin(rot.y * 0.5f), cy = std::cos(rot.y * 0.5f);
			const float sz = std::sin(rot.z * 0.5f), cz = std::cos(rot.z * 0.5f);
			return { cz * cy * cx + sz * sy * sx,
				cz * cy * sx - sz * sy * cx,
				cz * sy * cx + sz * cy * sx,
				sz * cy * cx - cz * sy * sx };
		}

		Quaternion Normalize(const Quaternion &q)
		{
			const float length = std::sqrt(q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z);
			if (length <= std::numeric_limits<float>::epsilon())
				return {};
			return { q.w / length, q.x / length, q.y / length, q.z / length };
		}

		Quaternion Slerp(const Quaternion &from, Quaternion to, float amount)
		{
			float dot = from.w * to.w + from.x * to.x + from.y * to.y + from.z * to.z;
			if (dot < 0.0f)
			{
				dot = -dot;
				to = { -to.w, -to.x, -to.y, -to.z };
			}
			if (dot > 0.9995f)
				return Normalize({ from.w + amount * (to.w - from.w),
					from.x + amount * (to.x - from.x),
					from.y + amount * (to.y - from.y),
					from.z + amount * (to.z - from.z) });

			const float angle = std::acos(std::clamp(dot, -1.0f, 1.0f));
			const float a = std::sin((1.0f - amount) * angle) / std::sin(angle);
			const float b = std::sin(amount * angle) / std::sin(angle);
			return Normalize({ a * from.w + b * to.w, a * from.x + b * to.x,
				a * from.y + b * to.y, a * from.z + b * to.z });
		}

		Matrix4 QuaternionMatrix(const Quaternion &q, const StudioModel::Vec3 &pos)
		{
			const Quaternion n = Normalize(q);
			Matrix4 out;
			out.m[0] = 1 - 2 * (n.y * n.y + n.z * n.z);
			out.m[1] = 2 * (n.x * n.y + n.w * n.z);
			out.m[2] = 2 * (n.x * n.z - n.w * n.y);
			out.m[4] = 2 * (n.x * n.y - n.w * n.z);
			out.m[5] = 1 - 2 * (n.x * n.x + n.z * n.z);
			out.m[6] = 2 * (n.y * n.z + n.w * n.x);
			out.m[8] = 2 * (n.x * n.z + n.w * n.y);
			out.m[9] = 2 * (n.y * n.z - n.w * n.x);
			out.m[10] = 1 - 2 * (n.x * n.x + n.y * n.y);
			out.m[12] = pos.x; out.m[13] = pos.y; out.m[14] = pos.z; out.m[15] = 1;
			return out;
		}

		// Build a bone's local matrix from position (translation) + rotation
		// (euler angles). Layout matches the parser's rest bake in
		// ParseBodyParts so ApplyFrame(-1) reproduces the loaded default pose.
		Matrix4 LocalBoneMatrix(const StudioModel::Vec3 &pos, const StudioModel::Vec3 &rot)
		{
			const float cx = std::cos(rot.x), sx = std::sin(rot.x);
			const float cy = std::cos(rot.y), sy = std::sin(rot.y);
			const float cz = std::cos(rot.z), sz = std::sin(rot.z);
			Matrix4 out;
			out.m[0] = cy * cz; out.m[1] = cy * sz; out.m[2] = -sy;
			out.m[4] = sx * sy * cz - cx * sz; out.m[5] = sx * sy * sz + cx * cz; out.m[6] = sx * cy;
			out.m[8] = cx * sy * cz + sx * sz; out.m[9] = cx * sy * sz - sx * cz; out.m[10] = cx * cy;
			out.m[3] = 0; out.m[7] = 0; out.m[11] = 0; out.m[15] = 1;
			out.m[12] = pos.x; out.m[13] = pos.y; out.m[14] = pos.z;
			return out;
		}

		// Column-major 4x4 product: out = a * b (b applied first, like GLM).
		Matrix4 Multiply(const Matrix4 &a, const Matrix4 &b)
		{
			Matrix4 out{};
			for (int r = 0; r < 4; ++r)
				for (int c = 0; c < 4; ++c)
					out.m[r * 4 + c] = a.m[r * 4 + 0] * b.m[0 * 4 + c] +
						a.m[r * 4 + 1] * b.m[1 * 4 + c] +
						a.m[r * 4 + 2] * b.m[2 * 4 + c] +
						a.m[r * 4 + 3] * b.m[3 * 4 + c];
			return out;
		}

		StudioModel::Vec3 TransformPoint(const StudioModel::Vec3 &v, const Matrix4 &m)
		{
			return {
				m.m[0] * v.x + m.m[4] * v.y + m.m[8] * v.z + m.m[12],
				m.m[1] * v.x + m.m[5] * v.y + m.m[9] * v.z + m.m[13],
				m.m[2] * v.x + m.m[6] * v.y + m.m[10] * v.z + m.m[14],
			};
		}

		// For direction vectors (normals), not points: applies only the
		// rotation part of the matrix, dropping the translation. LocalBoneMatrix
		// never puts scale into the rotation block, so this pure-rotation
		// submatrix is orthogonal and can be used directly (no inverse-transpose
		// needed -- for an orthogonal matrix R, (R^-1)^T == R).
		StudioModel::Vec3 TransformDirection(const StudioModel::Vec3 &v, const Matrix4 &m)
		{
			return {
				m.m[0] * v.x + m.m[4] * v.y + m.m[8] * v.z,
				m.m[1] * v.x + m.m[5] * v.y + m.m[9] * v.z,
				m.m[2] * v.x + m.m[6] * v.y + m.m[10] * v.z,
			};
		}

		// Walk the RLE span stream to find the span containing `frame`.
		// Returns the index of the span header element; `k` holds the residual
		// frame offset inside that span. Mirrors HLAM's CalculateBoneQuaternion
		// / CalculateBonePosition pointer walk over mstudioanimvalue_t.
		size_t LocateSpan(const StudioModel::AnimChannel &channel, int frame, int &k)
		{
			k = frame;
			size_t pos = 0;
			while (pos < channel.size())
			{
				const int valid = static_cast<int>(channel[pos]) & 0xFF;
				const int total = (static_cast<int>(channel[pos]) >> 8) & 0xFF;
				if (total <= k)
				{
					k -= total;
					pos += 1 + valid;
				}
				else
				{
					break;
				}
			}
			return pos;
		}

		float SafeValue(const StudioModel::AnimChannel &channel, size_t pos, size_t index)
		{
			const size_t idx = pos + index;
			return idx < channel.size() ? static_cast<float>(channel[idx]) : 0.0f;
		}

		// Value of the key *after* `held` for interpolation. If the channel has no
		// such key (last span of the channel) keep the current value instead of
		// reading 0, which would mean "rest pose" and make the animation slide
		// back to the bind pose.
		float NextKeyOrHold(const StudioModel::AnimChannel &channel, size_t pos,
			size_t index, float held)
		{
			const size_t idx = pos + index;
			return idx < channel.size() ? static_cast<float>(channel[idx]) : held;
		}

		// Port of HLAM CalculateBonePosition: linear interpolation of a single
		// position axis, producing the final value for the given frame.
		float CalcBonePositionAxis(const StudioModel::AnimChannel &channel, int frame,
			float fract, float base, float scale)
		{
			if (channel.empty())
				return base;
			int k = 0;
			const size_t pos = LocateSpan(channel, frame, k);
			if (pos >= channel.size())
				return base;  // Frame past the spans: hold the base pose.
			const int valid = static_cast<int>(channel[pos]) & 0xFF;
			const int total = (static_cast<int>(channel[pos]) >> 8) & 0xFF;

			if (valid > k)
			{
				if (valid > k + 1)
				{
					return base +
						(SafeValue(channel, pos, 1 + k) * (1.0f - fract) +
							fract * SafeValue(channel, pos, 2 + k)) * scale;
				}
				return base + SafeValue(channel, pos, 1 + k) * scale;
			}

			if (total <= k + 1)
			{
				const float held = SafeValue(channel, pos, valid);
				return base +
					(held * (1.0f - fract) +
						fract * NextKeyOrHold(channel, pos, valid + 2, held)) * scale;
			}
			return base + SafeValue(channel, pos, valid) * scale;
		}

		// Port of HLAM CalculateBoneQuaternion: read the two angle values that
		// surround `frame` and write their final (rest + delta*scale) values.
		void CalcBoneQuaternionAxis(const StudioModel::AnimChannel &channel, int frame,
			float base, float scale, float &angle1, float &angle2)
		{
			angle1 = angle2 = base;
			if (channel.empty())
				return;
			int k = 0;
			const size_t pos = LocateSpan(channel, frame, k);
			if (pos >= channel.size())
				return;  // Frame past the spans: angles stay at base.
			const int valid = static_cast<int>(channel[pos]) & 0xFF;
			const int total = (static_cast<int>(channel[pos]) >> 8) & 0xFF;

			float v1, v2;
			if (valid > k)
			{
				v1 = SafeValue(channel, pos, 1 + k);
				if (valid > k + 1)
				{
					v2 = SafeValue(channel, pos, 2 + k);
				}
				else if (total > k + 1)
				{
					v2 = v1;
				}
				else
				{
					v2 = NextKeyOrHold(channel, pos, valid + 2, v1);
				}
			}
			else
			{
				v1 = SafeValue(channel, pos, valid);
				if (total > k + 1)
					v2 = v1;
				else
					v2 = NextKeyOrHold(channel, pos, valid + 2, v1);
			}

			angle1 = base + v1 * scale;
			angle2 = base + v2 * scale;
		}
	}

	namespace
	{
		bool SameBoneName(const std::string &a, const std::string &b)
		{
			return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
				[](unsigned char x, unsigned char y) { return std::tolower(x) == std::tolower(y); });
		}

		// Rigid inverse of a bone world matrix (rotation block orthonormal,
		// row-vector convention: p' = p * R + t).
		Matrix4 InvertRigid(const Matrix4 &a)
		{
			Matrix4 out;
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					out.m[r * 4 + c] = a.m[c * 4 + r];
			for (int c = 0; c < 3; ++c)
				out.m[12 + c] = -(a.m[12] * out.m[0 * 4 + c] + a.m[13] * out.m[1 * 4 + c] +
					a.m[14] * out.m[2 * 4 + c]);
			out.m[15] = 1.0f;
			return out;
		}

		Matrix4 ToMatrix4(const std::array<float, 16> &a)
		{
			Matrix4 out;
			std::copy(a.begin(), a.end(), out.m);
			return out;
		}
	}

	// ---- Version 2026 ------------------------------------------------------
	//
	// Texture entry (96 bytes, at studiohdr.textureindex):
	//   char name[64]; int flags; int format; int width, height; int mipCount;
	//   int dataIndex; int dataSize; int 0
	// format 8 = BC7 (BPTC): dataIndex points at the mip chain, mip 0 first, no
	// DDS header, no palette. Only mip 0 is decoded. No other format code has
	// been seen; anything else gets a magenta placeholder so the rest of the
	// model still opens.
	void StudioModel::ParseTextures2026(const Header &h)
	{
		textures_.clear();
		if (h.numTextures <= 0 || h.textureIndex <= 0)
			return;

		constexpr size_t kStride = 96;
		if (!InRange(static_cast<size_t>(h.textureIndex),
			kStride * static_cast<size_t>(h.numTextures), size_))
			throw std::runtime_error("model: texture table out of range");

		for (int i = 0; i < h.numTextures; ++i)
		{
			const int off = h.textureIndex + i * static_cast<int>(kStride);
			Texture tex;
			tex.name = ReadFixedString(Ptr(off), kMaxTextureName);
			tex.envMapToken = EnvMapTokenFromTextureName(tex.name);
			DecodeDollarTextureState(tex.name.c_str(), tex.fullbright, tex.twoSided);
			tex.flags = Int(off + 64);
			const int format = Int(off + 68);
			tex.width = Int(off + 72);
			tex.height = Int(off + 76);
			const int index = Int(off + 84);

			if (tex.width <= 0 || tex.height <= 0 || tex.width > 8192 || tex.height > 8192)
				throw std::runtime_error("model: invalid texture dimensions");
			if (format != 8)
			{
				QImage placeholder(tex.width, tex.height, QImage::Format_ARGB32);
				uint32_t *px = reinterpret_cast<uint32_t *>(placeholder.bits());
				for (size_t p = 0, n = static_cast<size_t>(tex.width) * tex.height; p < n; ++p)
					px[p] = 0xFFFF00FFu;
				tex.image = std::move(placeholder);
				textures_.push_back(std::move(tex));
				continue;
			}
			const size_t mip0Bytes = static_cast<size_t>((tex.width + 3) / 4) *
				static_cast<size_t>((tex.height + 3) / 4) * 16;
			if (index <= 0 || !InRange(static_cast<size_t>(index), mip0Bytes, size_))
				throw std::runtime_error("model: texture data out of range");

			QImage image(tex.width, tex.height, QImage::Format_ARGB32);
			std::vector<uint8_t> rgba(static_cast<size_t>(tex.width) * tex.height * 4);
			DecompressBC7(Ptr(index), tex.width, tex.height, rgba.data());

			// Version 2026 files normally keep a real alpha channel: deimos_zombi_host
			// has thousands of fully transparent texels and needs no colour key.
			// resident_zombi_origin is the other kind - it was converted from 8-bit
			// art whose cut-out was the palette key colour, and the BC7 alpha came
			// out opaque. The newer CSO pipeline uses pure cyan for that key (the
			// cyan outline around the seams of the clothing atlas, which the mesh
			// does sample), so recover the holes the way the client must: only
			// when the masked flag is set and there is no genuine transparency.
			tex.cutout = Texture::Cutout::None;
			if ((tex.flags & 0x40) != 0)
			{
				const size_t pixelCount = static_cast<size_t>(tex.width) * tex.height;
				bool hasAlpha = false;
				for (size_t p = 0; p < pixelCount && !hasAlpha; ++p)
					hasAlpha = rgba[p * 4 + 3] < 128;
				if (!hasAlpha)
				{
					bool keyedCyan = false;
					for (size_t p = 0; p < pixelCount; ++p)
					{
						// BC7 stores the key colour lossily, so match near-cyan
						// rather than only the exact (0, 255, 255) value.
						if (rgba[p * 4 + 0] <= 64 && rgba[p * 4 + 1] >= 224 &&
							rgba[p * 4 + 2] >= 224)
						{
							rgba[p * 4 + 3] = 0;
							keyedCyan = true;
						}
					}
					if (keyedCyan)
						tex.cutout = Texture::Cutout::CyanChroma;
				}
			}

			uint32_t *dst = reinterpret_cast<uint32_t *>(image.bits());
			for (size_t p = 0, n = static_cast<size_t>(tex.width) * tex.height; p < n; ++p)
				dst[p] = (uint32_t(rgba[p * 4 + 3]) << 24) | (uint32_t(rgba[p * 4 + 0]) << 16) |
					(uint32_t(rgba[p * 4 + 1]) << 8) | uint32_t(rgba[p * 4 + 2]);

			if (tex.cutout == Texture::Cutout::CyanChroma)
				BleedCutoutColour(image);

			tex.image = std::move(image);
			textures_.push_back(std::move(tex));
		}
	}

	// Geometry blocks of a version 2026 file (bodypart table is unchanged):
	//   model, 76 bytes: char name[64]; float radius; int numMesh; int meshIndex
	//   mesh,  32 bytes: int numVerts, vertIndex, numIndices, indexIndex,
	//                    numSubMesh, subMeshIndex, 0, 0
	//   submesh: int skinRef (index into the skin table), firstIndex, indexCount
	//            -- ranges of the mesh's index list, each drawn with its own
	//            texture. 12-byte entries (v_lightningmelee has 8 of them for
	//            17 textures); another published converter assumes 16, so
	//            both strides are tried. The ranges do NOT have to tile the
	//            index list: the engine just draws [firstIndex, firstIndex +
	//            indexCount) for every entry, and real files overlap or leave
	//            gaps (v_lightningmelee: the little glass/coil panels). So a
	//            table that tiles exactly is preferred (it also decides the
	//            stride), otherwise every entry whose range lies inside the
	//            index list is used as stored. One Mesh per submesh.
	//   vertex, 48 bytes: float pos[3], normal[3], uv[2];   (bind pose, model
	//                     space; uv is in 0..1 over the texture, v not flipped.
	//                     Kept normalised, see Mesh::uvNormalized: the embedded
	//                     texture is frequently a 4x1 stub for an external .dds
	//                     of another size, so texel units would be wrong.)
	//                     uint8 bone[4]; uint8 weight[4] (sum 255);
	//                     int flag (0/1, meaning unknown); int 0
	//   indices: uint32 triangle list, relative to the mesh's own vertices.
	void StudioModel::ParseBodyParts2026(const Header &h)
	{
		bodyParts_.clear();
		inverseRest_.clear();
		if (h.numBodyParts <= 0 || h.bodyPartIndex <= 0)
			return;

		constexpr size_t kBodyPartStride = kMaxBodyPartName + 4 + 4 + 4;
		constexpr size_t kModelStride = 76;
		constexpr size_t kMeshStride = 32;
		constexpr size_t kVertexStride = 48;
		if (!InRange(static_cast<size_t>(h.bodyPartIndex),
			kBodyPartStride * static_cast<size_t>(h.numBodyParts), size_))
			throw std::runtime_error("model: bodypart table out of range");

		// Rest-pose world matrix of every bone and its inverse; vertices are
		// stored in bind space, skinning needs them in bone space.
		std::vector<Matrix4> restWorld(bones_.size());
		inverseRest_.resize(bones_.size());
		for (size_t i = 0; i < bones_.size(); ++i)
		{
			const Matrix4 local = LocalBoneMatrix(bones_[i].position, bones_[i].rotation);
			const int parent = bones_[i].parent;
			restWorld[i] = (parent >= 0 && parent < static_cast<int>(i))
				? Multiply(local, restWorld[static_cast<size_t>(parent)])
				: local;
			const Matrix4 inv = InvertRigid(restWorld[i]);
			std::copy(inv.m, inv.m + 16, inverseRest_[i].begin());
		}

		for (int bp = 0; bp < h.numBodyParts; ++bp)
		{
			const int off = h.bodyPartIndex + bp * static_cast<int>(kBodyPartStride);
			BodyPart part;
			part.name = ReadFixedString(Ptr(off), kMaxBodyPartName);
			const int numModels = Int(off + kMaxBodyPartName);
			part.base = std::max(Int(off + kMaxBodyPartName + 4), 1);
			const int modelIndex = Int(off + kMaxBodyPartName + 8);

			if (numModels <= 0 || modelIndex <= 0)
			{
				bodyParts_.push_back(std::move(part));
				continue;
			}
			if (!InRange(static_cast<size_t>(modelIndex),
				kModelStride * static_cast<size_t>(numModels), size_))
				throw std::runtime_error("model: submodel table out of range");

			for (int mi = 0; mi < numModels; ++mi)
			{
				const int moff = modelIndex + mi * static_cast<int>(kModelStride);
				SubModel sub;
				sub.name = ReadFixedString(Ptr(moff), kMaxSubModelName);
				sub.radius = Float(moff + 64);
				const int numMesh = Int(moff + 68);
				const int meshIndex = Int(moff + 72);

				if (numMesh > 0 && meshIndex > 0)
				{
					if (!InRange(static_cast<size_t>(meshIndex),
						kMeshStride * static_cast<size_t>(numMesh), size_))
						throw std::runtime_error("model: mesh table out of range");

					for (int q = 0; q < numMesh; ++q)
					{
						const int me = meshIndex + q * static_cast<int>(kMeshStride);
						const int numVerts = Int(me);
						const int vertIndex = Int(me + 4);
						const int numIndices = Int(me + 8);
						const int indexIndex = Int(me + 12);
						const int numSubMesh = Int(me + 16);
						const int subMeshIndex = Int(me + 20);

						if (numVerts <= 0 || numIndices < 3 || vertIndex <= 0 ||
							indexIndex <= 0)
						{
							sub.meshes.push_back(Mesh());
							continue;
						}
						if (!InRange(static_cast<size_t>(vertIndex),
							kVertexStride * static_cast<size_t>(numVerts), size_) ||
							!InRange(static_cast<size_t>(indexIndex),
								sizeof(uint32_t) * static_cast<size_t>(numIndices), size_))
							throw std::runtime_error("model: mesh geometry out of range");

						// Submesh table: (skinRef, firstIndex, indexCount) ranges
						// of the index list, each with its own texture. 12-byte
						// entries in every file seen; a 16-byte stride is
						// accepted too.
						//
						// The engine draws [first, first + count) of every entry
						// as stored, and the ranges are NOT guaranteed to tile
						// the list: v_lightningmelee overlaps and leaves gaps in
						// its small glass/coil panels (skins 0/1/3/4), yet is
						// drawn fine in game. Requiring an exact tiling made this
						// whole model fall back to "one submesh on skin ref 1"
						// -- the 20000 indices of the sword body were then drawn
						// with a 128x128 glass texture.
						//
						// So: a table that tiles the list exactly wins (and picks
						// the stride, which a stray 16-byte layout would not
						// survive); failing that, the 12-byte table is used as
						// stored as long as every range lies inside the list.
						// Without a usable table the whole list is one submesh on
						// the skin ref stored at subMeshIndex.
						struct SubRange
						{
							int skinRef = 0;
							int first = 0;
							int count = 0;
						};
						std::vector<SubRange> ranges;
						if (numSubMesh > 0 && numSubMesh <= 64 && subMeshIndex > 0)
						{
							const auto readTable = [&](size_t entryStride, bool requireTiling,
								std::vector<SubRange> &table) -> bool
							{
								// Every entry but the last is entryStride long; only
								// the first 12 bytes of the last one are read.
								const size_t tableBytes =
									entryStride * static_cast<size_t>(numSubMesh - 1) + 12;
								if (!InRange(static_cast<size_t>(subMeshIndex), tableBytes, size_))
									return false;
								table.clear();
								int expectedStart = 0;
								for (int k = 0; k < numSubMesh; ++k)
								{
									const int e = subMeshIndex + k * static_cast<int>(entryStride);
									const SubRange r{ Int(e), Int(e + 4), Int(e + 8) };
									if (r.skinRef < 0 || r.first < 0 || r.count < 0 ||
										r.first % 3 != 0 || r.count % 3 != 0 ||
										r.first > numIndices || r.count > numIndices - r.first)
										return false;
									if (requireTiling && r.first != expectedStart)
										return false;
									expectedStart = r.first + r.count;
									table.push_back(r);
								}
								return !requireTiling || expectedStart == numIndices;
							};

							std::vector<SubRange> trial;
							for (const size_t entryStride : { size_t(12), size_t(16) })
							{
								if (readTable(entryStride, true, trial))
								{
									ranges = std::move(trial);
									break;
								}
							}
							if (ranges.empty() && readTable(12, false, trial))
								ranges = std::move(trial);
						}
						if (ranges.empty())
						{
							const int skin = (subMeshIndex > 0 &&
								InRange(static_cast<size_t>(subMeshIndex), sizeof(int32_t), size_))
								? Int(subMeshIndex) : 0;
							ranges.push_back({ skin, 0, numIndices - numIndices % 3 });
						}

						// Vertices of this mesh, shared by all its submeshes. The
						// UVs stay 0..1 (Mesh::uvNormalized): which texture a
						// submesh ends up with -- and its size -- is only known
						// after the external textures were bound.
						std::vector<float> rawU(static_cast<size_t>(numVerts));
						std::vector<float> rawV(static_cast<size_t>(numVerts));
						const size_t baseVert = sub.rawVerts.size();
						for (int i = 0; i < numVerts; ++i)
						{
							const int v = vertIndex + i * static_cast<int>(kVertexStride);
							sub.rawVerts.push_back({ Float(v), Float(v + 4), Float(v + 8) });
							sub.rawNorms.push_back({ Float(v + 12), Float(v + 16), Float(v + 20) });
							rawU[static_cast<size_t>(i)] = Float(v + 24);
							rawV[static_cast<size_t>(i)] = Float(v + 28);

							VertexWeights vw;
							int sum = 0;
							for (int k = 0; k < 4; ++k)
							{
								vw.bones[static_cast<size_t>(k)] = base_[v + 32 + k];
								sum += base_[v + 36 + k];
							}
							for (int k = 0; k < 4; ++k)
								vw.weights[static_cast<size_t>(k)] = sum > 0
									? static_cast<float>(base_[v + 36 + k]) / static_cast<float>(sum)
									: (k == 0 ? 1.0f : 0.0f);
							sub.vertWeights.push_back(vw);
						}

						for (const SubRange &range : ranges)
						{
							Mesh mesh;
							mesh.skinref = range.skinRef;
							mesh.uvNormalized = true;

							const int numTris = range.count / 3;
							mesh.triangles.reserve(static_cast<size_t>(numTris));
							for (int t = 0; t < numTris; ++t)
							{
								uint32_t idx[3];
								std::memcpy(idx, base_ + indexIndex +
									(static_cast<size_t>(range.first) +
										static_cast<size_t>(t) * 3) * sizeof(uint32_t),
									sizeof(idx));
								if (idx[0] >= static_cast<uint32_t>(numVerts) ||
									idx[1] >= static_cast<uint32_t>(numVerts) ||
									idx[2] >= static_cast<uint32_t>(numVerts))
									continue;  // corrupt index: skip the triangle

								Triangle tri;
								const int g[3] = {
									static_cast<int>(baseVert + idx[0]),
									static_cast<int>(baseVert + idx[1]),
									static_cast<int>(baseVert + idx[2]) };
								tri.a = sub.rawVerts[static_cast<size_t>(g[0])];
								tri.b = sub.rawVerts[static_cast<size_t>(g[1])];
								tri.c = sub.rawVerts[static_cast<size_t>(g[2])];
								tri.na = sub.rawNorms[static_cast<size_t>(g[0])];
								tri.nb = sub.rawNorms[static_cast<size_t>(g[1])];
								tri.nc = sub.rawNorms[static_cast<size_t>(g[2])];
								tri.sa = rawU[idx[0]]; tri.ta = rawV[idx[0]];
								tri.sb = rawU[idx[1]]; tri.tb = rawV[idx[1]];
								tri.sc = rawU[idx[2]]; tri.tc = rawV[idx[2]];
								tri.texture = mesh.skinref;
								tri.vertA = g[0]; tri.vertB = g[1]; tri.vertC = g[2];
								tri.normA = g[0]; tri.normB = g[1]; tri.normC = g[2];
								// Dominant bone only for the legacy fields; the real
								// (weighted) skinning happens in ApplyFrame.
								tri.boneA = sub.vertWeights[static_cast<size_t>(g[0])].bones[0];
								tri.boneB = sub.vertWeights[static_cast<size_t>(g[1])].bones[0];
								tri.boneC = sub.vertWeights[static_cast<size_t>(g[2])].bones[0];
								tri.normBoneA = tri.boneA;
								tri.normBoneB = tri.boneB;
								tri.normBoneC = tri.boneC;
								mesh.triangles.push_back(tri);
							}
							sub.meshes.push_back(std::move(mesh));
						}
					}
				}
				part.models.push_back(std::move(sub));
			}
			bodyParts_.push_back(std::move(part));
		}
	}

	void StudioModel::SetBlending(int index, float value)
	{
		if (index >= 0 && index < 2)
			blending_[index] = std::clamp(value, 0.0f, 255.0f);
	}

	float StudioModel::Blending(int index) const
	{
		return index >= 0 && index < 2 ? blending_[index] : 0.0f;
	}

	std::vector<std::array<float, 16>> StudioModel::PoseBones(int sequenceIndex, float frame,
		const StudioModel *mergeWith) const
	{
		// Gather the per-bone local matrices from the selected sequence pose.
		std::vector<Matrix4> localBones;
		const bool haveSequence = sequenceIndex >= 0 &&
			sequenceIndex < static_cast<int>(sequences_.size());
		if (haveSequence && decodedSequences_.size() == sequences_.size())
		{
			const Sequence &seq = sequences_[static_cast<size_t>(sequenceIndex)];
			const DecodedSequence &decoded =
				decodedSequences_[static_cast<size_t>(sequenceIndex)];
			localBones.resize(bones_.size());

			// Same rule as the GoldSource engine (StudioCalcRotations): the last
			// frame is the end of the loop, anything beyond it restarts at 0.
			// Without this a frame in (N-1, N) has no "next" key to interpolate
			// to and the pose slides towards the bone's rest pose.
			float clampedFrame = frame;
			if (seq.numframes > 0)
			{
				if (clampedFrame > static_cast<float>(seq.numframes - 1))
					clampedFrame = 0.0f;
				else if (clampedFrame < 0.0f)
					clampedFrame = 0.0f;
			}
			int frameIdx = static_cast<int>(std::floor(clampedFrame));
			const float fract = clampedFrame - std::floor(clampedFrame);

			// Rotation quantisation step per axis: the bone's own scale for
			// sequences of the .mdl (and CSO .seq groups 1-2); later .seq groups
			// store angles as radians * 10240 (so +-pi = +-32170, the maximum seen
			// in the data is 32169), identical for every bone and axis.
			constexpr float kUniformRotScale = 1.0f / 10240.0f;

			// Local pose (position + rotation) of every bone for ONE blend of the
			// sequence (StudioCalcRotations in the engine).
			const auto computePose = [&](const std::vector<BoneAnim> *blend,
				std::vector<BonePose> &out)
			{
				out.resize(bones_.size());
				for (size_t i = 0; i < bones_.size(); ++i)
				{
					const Bone &bone = bones_[i];
					Vec3 pos = bone.position;
					Vec3 rot1 = bone.rotation;
					Vec3 rot2 = bone.rotation;
					// A few files mix both encodings: a second skeleton inside
					// a radians * 10240 file still needs the bone's own scales
					// (Sequence::mdlScaledBones).
					const bool mdlScale = !seq.uniformRotationScale ||
						(i < seq.mdlScaledBones.size() && seq.mdlScaledBones[i] != 0);
					const float rotScale[3] = {
						mdlScale ? bone.scale[3] : kUniformRotScale,
						mdlScale ? bone.scale[4] : kUniformRotScale,
						mdlScale ? bone.scale[5] : kUniformRotScale };

					if (blend)
					{
						const BoneAnim &ba = (*blend)[i];
						// Position axes X,Y,Z (channels 0..2) are interpolated
						// linearly. Rotation axes XR,YR,ZR (channels 3..5) are
						// slerped between quaternions, matching the engine.
						pos.x = CalcBonePositionAxis(ba.channels[0], frameIdx, fract,
							bone.position.x, bone.scale[0]);
						pos.y = CalcBonePositionAxis(ba.channels[1], frameIdx, fract,
							bone.position.y, bone.scale[1]);
						pos.z = CalcBonePositionAxis(ba.channels[2], frameIdx, fract,
							bone.position.z, bone.scale[2]);

						CalcBoneQuaternionAxis(ba.channels[3], frameIdx,
							bone.rotation.x, rotScale[0], rot1.x, rot2.x);
						CalcBoneQuaternionAxis(ba.channels[4], frameIdx,
							bone.rotation.y, rotScale[1], rot1.y, rot2.y);
						CalcBoneQuaternionAxis(ba.channels[5], frameIdx,
							bone.rotation.z, rotScale[2], rot1.z, rot2.z);
					}

					if (haveSequence && seq.motionbone == static_cast<int>(i))
					{
						// Zero locked motion axes so the model stays rooted
						// instead of translating along its travel direction.
						if (seq.motiontype & 1) pos.x = 0.0f;  // X
						if (seq.motiontype & 2) pos.y = 0.0f;  // Y
						if (seq.motiontype & 4) pos.z = 0.0f;  // Z
					}

					// Match HLAM: convert both keyframe Euler rotations to
					// quaternions, then slerp. Linear Euler interpolation flips
					// limbs when an angle crosses its wrap boundary.
					out[i] = { pos, Slerp(QuaternionFromEuler(rot1),
						QuaternionFromEuler(rot2), fract) };
				}
			};

			// SlerpBones of the engine: `to` moves towards `from` by s.
			const auto slerpBones = [&](std::vector<BonePose> &to,
				const std::vector<BonePose> &from, double sd)
			{
				const float t = static_cast<float>(std::clamp(sd, 0.0, 1.0));
				for (size_t i = 0; i < to.size(); ++i)
				{
					to[i].q = Slerp(to[i].q, from[i].q, t);
					to[i].pos = to[i].pos * (1.0f - t) + from[i].pos * t;
				}
			};

			// A sequence may hold several blends (CS player models: 9 = a 3x3 grid
			// of aim directions, rest neighbours). The engine mixes them with the
			// "blending" controllers; blend 0 alone is just one corner of the grid
			// (head/torso/arms visibly turned). Same algorithm as the engine and as
			// HLAM's BoneTransformer::SetUpBones.
			const auto &blends = decoded.blends;
			const size_t blendCount = blends.size();
			std::vector<BonePose> poses[4];
			if (blendCount == 9)
			{
				const double bx = blending_[0], by = blending_[1];
				double ix, iy;
				size_t pick[4];
				if (bx > 127.0)
				{
					ix = (bx - 127.0) * 2.0;
					if (by > 127.0)
					{
						iy = (by - 127.0) * 2.0;
						pick[0] = 4; pick[1] = 5; pick[2] = 7; pick[3] = 8;
					}
					else
					{
						iy = by * 2.0;
						pick[0] = 1; pick[1] = 2; pick[2] = 4; pick[3] = 5;
					}
				}
				else
				{
					ix = bx * 2.0;
					if (by <= 127.0)
					{
						iy = by * 2.0;
						pick[0] = 0; pick[1] = 1; pick[2] = 3; pick[3] = 4;
					}
					else
					{
						iy = (by - 127.0) * 2.0;
						pick[0] = 3; pick[1] = 4; pick[2] = 6; pick[3] = 7;
					}
				}
				for (int k = 0; k < 4; ++k)
					computePose(&blends[pick[k]], poses[k]);
				slerpBones(poses[0], poses[1], ix / 255.0);
				slerpBones(poses[2], poses[3], ix / 255.0);
				slerpBones(poses[0], poses[2], iy / 255.0);
			}
			else
			{
				computePose(blendCount > 0 ? &blends[0] : nullptr, poses[0]);
				if (blendCount > 1)
				{
					computePose(&blends[1], poses[1]);
					slerpBones(poses[0], poses[1], blending_[0] / 255.0);
					if (blendCount == 4)
					{
						computePose(&blends[2], poses[2]);
						computePose(&blends[3], poses[3]);
						slerpBones(poses[2], poses[3], blending_[0] / 255.0);
						slerpBones(poses[0], poses[2], blending_[1] / 255.0);
					}
				}
			}

			for (size_t i = 0; i < bones_.size(); ++i)
				localBones[i] = QuaternionMatrix(poses[0][i].q, poses[0][i].pos);
		}
		else
		{
			// Rest pose: just the bone's own position/rotation, as the parser
			// bakes for the default view.
			localBones.resize(bones_.size());
			for (size_t i = 0; i < bones_.size(); ++i)
			{
				const Bone &bone = bones_[i];
				localBones[i] = LocalBoneMatrix(bone.position, bone.rotation);
			}
		}

		// Compose into world (model) space, matching the parser's rest bake.
		std::vector<std::array<float, 16>> world(bones_.size());
		std::vector<bool> done(bones_.size(), false);
		for (size_t i = 0; i < bones_.size(); ++i)
		{
			// A view model part's bone that the main model also has copies it.
			if (mergeWith != nullptr)
			{
				const size_t count = std::min(mergeWith->bones_.size(), mergeWith->worldBones_.size());
				for (size_t j = 0; j < count; ++j)
				{
					if (!SameBoneName(bones_[i].name, mergeWith->bones_[j].name))
						continue;
					world[i] = mergeWith->worldBones_[j];
					done[i] = true;
					break;
				}
				if (done[i])
					continue;
			}
			const int parent = bones_[i].parent;
			const Matrix4 m = parent >= 0 && parent < static_cast<int>(bones_.size())
				? Multiply(localBones[i], ToMatrix4(world[static_cast<size_t>(parent)]))
				: localBones[i];
			std::copy(std::begin(m.m), std::end(m.m), world[i].begin());
		}
		return world;
	}

	bool StudioModel::CurrentAttachmentPosition(int attachment, Vec3 &out) const
	{
		if (attachment < 0 || attachment >= static_cast<int>(attachments_.size()))
			return false;
		const Attachment &a = attachments_[static_cast<size_t>(attachment)];
		if (worldBones_.empty())
			return AttachmentPosition(-1, 0.0f, attachment, out);
		if (a.bone < 0 || a.bone >= static_cast<int>(worldBones_.size()))
			return false;
		out = TransformPoint(a.origin, ToMatrix4(worldBones_[static_cast<size_t>(a.bone)]));
		return true;
	}

	bool StudioModel::AttachmentPosition(int sequenceIndex, float frame, int attachment, Vec3 &out) const
	{
		if (attachment < 0 || attachment >= static_cast<int>(attachments_.size()))
			return false;
		const Attachment &a = attachments_[static_cast<size_t>(attachment)];
		if (a.bone < 0 || a.bone >= static_cast<int>(bones_.size()))
			return false;
		const auto world = PoseBones(sequenceIndex, frame, nullptr);
		out = TransformPoint(a.origin, ToMatrix4(world[static_cast<size_t>(a.bone)]));
		return true;
	}

	void StudioModel::ApplyFrame(int sequenceIndex, float frame, const StudioModel *mergeWith)
	{
		if (bones_.empty())
			return;
		worldBones_ = PoseBones(sequenceIndex, frame, mergeWith);
		if (bodyParts_.empty())
			return;
		std::vector<Matrix4> worldBones;
		worldBones.reserve(worldBones_.size());
		for (const auto &m : worldBones_)
			worldBones.push_back(ToMatrix4(m));

		// Version 2026: bind-space vertices with up to four weighted bones.
		// skin[i] takes a bind-space point into bone i's current pose.
		std::vector<Matrix4> skin;
		if (inverseRest_.size() == bones_.size())
		{
			skin.resize(bones_.size());
			for (size_t i = 0; i < bones_.size(); ++i)
				skin[i] = Multiply(ToMatrix4(inverseRest_[i]), worldBones[i]);
		}

		// Re-skin every triangle.
		for (auto &bp : bodyParts_)
			for (auto &sub : bp.models)
			{
				if (!sub.vertWeights.empty() &&
					sub.vertWeights.size() == sub.rawVerts.size() && !skin.empty())
				{
					std::vector<Vec3> pos(sub.rawVerts.size());
					std::vector<Vec3> nrm(sub.rawVerts.size());
					for (size_t v = 0; v < pos.size(); ++v)
					{
						const VertexWeights &vw = sub.vertWeights[v];
						Vec3 p, n;
						float used = 0.0f;
						for (size_t k = 0; k < 4; ++k)
						{
							if (vw.weights[k] <= 0.0f || vw.bones[k] >= skin.size())
								continue;
							const Matrix4 &m = skin[vw.bones[k]];
							p = p + TransformPoint(sub.rawVerts[v], m) * vw.weights[k];
							n = n + TransformDirection(sub.rawNorms[v], m) * vw.weights[k];
							used += vw.weights[k];
						}
						if (used <= 0.0f)
						{
							p = sub.rawVerts[v];
							n = sub.rawNorms[v];
						}
						else if (used < 0.999f)
						{
							p = p * (1.0f / used);
							n = n * (1.0f / used);
						}
						const float len = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
						if (len > 1e-6f)
							n = n * (1.0f / len);
						pos[v] = p;
						nrm[v] = n;
					}
					for (auto &mesh : sub.meshes)
						for (auto &tri : mesh.triangles)
						{
							tri.a = pos[static_cast<size_t>(tri.vertA)];
							tri.b = pos[static_cast<size_t>(tri.vertB)];
							tri.c = pos[static_cast<size_t>(tri.vertC)];
							tri.na = nrm[static_cast<size_t>(tri.normA)];
							tri.nb = nrm[static_cast<size_t>(tri.normB)];
							tri.nc = nrm[static_cast<size_t>(tri.normC)];
						}
					continue;
				}
				if (sub.rawVerts.empty() || sub.vertBones.empty())
					continue;
				for (auto &mesh : sub.meshes)
					for (auto &tri : mesh.triangles)
					{
						if (tri.vertA >= 0 && tri.vertA < static_cast<int>(sub.rawVerts.size()) &&
							tri.boneA >= 0 && tri.boneA < static_cast<int>(worldBones.size()))
							tri.a = TransformPoint(sub.rawVerts[static_cast<size_t>(tri.vertA)],
								worldBones[static_cast<size_t>(tri.boneA)]);
						if (tri.vertB >= 0 && tri.vertB < static_cast<int>(sub.rawVerts.size()) &&
							tri.boneB >= 0 && tri.boneB < static_cast<int>(worldBones.size()))
							tri.b = TransformPoint(sub.rawVerts[static_cast<size_t>(tri.vertB)],
								worldBones[static_cast<size_t>(tri.boneB)]);
						if (tri.vertC >= 0 && tri.vertC < static_cast<int>(sub.rawVerts.size()) &&
							tri.boneC >= 0 && tri.boneC < static_cast<int>(worldBones.size()))
							tri.c = TransformPoint(sub.rawVerts[static_cast<size_t>(tri.vertC)],
								worldBones[static_cast<size_t>(tri.boneC)]);

						// Normals rotate with their bone, same as the rest-pose
						// bake: transform through the bone's world matrix.
						if (tri.normA >= 0 && tri.normA < static_cast<int>(sub.rawNorms.size()) &&
							tri.normBoneA >= 0 && tri.normBoneA < static_cast<int>(worldBones.size()))
							tri.na = TransformDirection(sub.rawNorms[static_cast<size_t>(tri.normA)],
								worldBones[static_cast<size_t>(tri.normBoneA)]);
						if (tri.normB >= 0 && tri.normB < static_cast<int>(sub.rawNorms.size()) &&
							tri.normBoneB >= 0 && tri.normBoneB < static_cast<int>(worldBones.size()))
							tri.nb = TransformDirection(sub.rawNorms[static_cast<size_t>(tri.normB)],
								worldBones[static_cast<size_t>(tri.normBoneB)]);
						if (tri.normC >= 0 && tri.normC < static_cast<int>(sub.rawNorms.size()) &&
							tri.normBoneC >= 0 && tri.normBoneC < static_cast<int>(worldBones.size()))
							tri.nc = TransformDirection(sub.rawNorms[static_cast<size_t>(tri.normC)],
								worldBones[static_cast<size_t>(tri.normBoneC)]);
					}
			}
	}
}
