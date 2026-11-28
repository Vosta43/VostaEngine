#pragma once

#include "Core.h"
#include "Asset/PakFormat.h"

#include <cstddef>
#include <cstdint>

namespace ve {
namespace pak {

	// Content keys are identified by id so one runtime can open archives built
	// for several projects. Id 0 is the key compiled into this engine and is
	// kept only for packages built before per-package keys existed; anything
	// else must be registered before the archive is opened.
	inline constexpr uint32_t kBuiltinKeyId = 0;

	VE_API bool keyById(uint32_t id, uint8_t out[kKeySize]);
	VE_API bool registerKey(uint32_t id, const uint8_t key[kKeySize]);

	// The packager writes a random key into this slot of the engine binary copy
	// it ships, so a package carries its own key instead of sharing a key that
	// is compiled into every runtime. The slot lives in a dedicated PE section
	// so the packager can find it without scanning code bytes, and keyById reads
	// it back at runtime. Layout: magic, id (u32 LE), masked key, mask.
	inline constexpr char kPackageKeySlotSection[8] = { '.', 'p', 'a', 'k', 'k', 'e', 'y', 0 };
	inline constexpr char kPackageKeySlotMagic[16] = {
		'V', 'E', 'P', 'K', 'G', 'S', 'L', 'O', 'T', '0', '0', '0', '0', '0', '0', '1',
	};
	inline constexpr size_t kPackageKeySlotIdOffset     = 16;
	inline constexpr size_t kPackageKeySlotMaskedOffset = 20;
	inline constexpr size_t kPackageKeySlotMaskOffset   = 52;
	inline constexpr size_t kPackageKeySlotSize         = 84;

	// Cryptographic random bytes for nonces. Returns false when the OS generator
	// fails; callers must not fall back to a weaker source.
	VE_API bool randomBytes(void* out, size_t size);

} // namespace pak
} // namespace ve
