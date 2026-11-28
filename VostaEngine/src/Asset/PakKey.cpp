#include "vepch.h"
#include "Asset/PakKey.h"

#include <array>
#include <cstddef>
#include <cstring>
#include <mutex>
#include <unordered_map>

#if defined(VE_PLATFORM_WINDOWS)
	#include <bcrypt.h>
	#pragma comment(lib, "bcrypt.lib")

	// The packager patches this section in the engine binary copy it ships.
	#pragma section(".pakkey", read, write)
	#define VE_PAKKEY_SLOT __declspec(allocate(".pakkey")) __declspec(align(16))
#else
	#include <cstdio>
	#define VE_PAKKEY_SLOT __attribute__((section(".pakkey"), aligned(16)))
#endif

namespace ve {
namespace pak {

	namespace {

		// Stored masked so the key does not appear as a readable byte string in
		// the shipped DLL. This raises the bar for casual extraction, nothing more.
		constexpr std::array<uint8_t, kKeySize> kMaskedKey = {
			0xF2, 0xDE, 0xBB, 0xE6, 0xE9, 0xF9, 0x8E, 0xDB,
			0xA2, 0x62, 0x25, 0x2E, 0xAB, 0x64, 0x90, 0x04,
			0x3D, 0x41, 0xAD, 0x2A, 0x7F, 0xEF, 0xED, 0x80,
			0x0F, 0x72, 0x54, 0x0B, 0x7A, 0x1D, 0x37, 0x0D,
		};

		constexpr std::array<uint8_t, kKeySize> kKeyMask = {
			0x59, 0xDC, 0x5F, 0xE2, 0x65, 0xE8, 0x6B, 0xEE,
			0x71, 0xF4, 0x77, 0xFA, 0x7D, 0x00, 0x83, 0x06,
			0x89, 0x0C, 0x8F, 0x12, 0x95, 0x18, 0x9B, 0x1E,
			0xA1, 0x24, 0xA7, 0x2A, 0xAD, 0x30, 0xB3, 0x36,
		};

		std::mutex g_mutex;
		std::unordered_map<uint32_t, std::array<uint8_t, kKeySize>> g_keys;

		void decodeBuiltin(uint8_t out[kKeySize]) {
			for (size_t i = 0; i < kKeySize; ++i)
				out[i] = static_cast<uint8_t>(kMaskedKey[i] ^ kKeyMask[i]);
		}

		struct PackageKeySlot {
			uint8_t  magic[sizeof(kPackageKeySlotMagic)];
			uint32_t keyId;
			uint8_t  maskedKey[kKeySize];
			uint8_t  mask[kKeySize];
		};
		static_assert(sizeof(PackageKeySlot) == kPackageKeySlotSize);
		static_assert(offsetof(PackageKeySlot, keyId) == kPackageKeySlotIdOffset);
		static_assert(offsetof(PackageKeySlot, maskedKey) == kPackageKeySlotMaskedOffset);
		static_assert(offsetof(PackageKeySlot, mask) == kPackageKeySlotMaskOffset);

		// Non-const and volatile: /LTCG must not fold the initializer into
		// keyById, because the shipped copy of this binary is patched on disk.
		VE_PAKKEY_SLOT
		volatile PackageKeySlot g_packageKeySlot = {
			{ 'V', 'E', 'P', 'K', 'G', 'S', 'L', 'O', 'T',
			  '0', '0', '0', '0', '0', '0', '1' },
			0, {}, {},
		};

		bool readSlotKey(uint32_t id, uint8_t out[kKeySize]) {
			const volatile uint8_t* slot =
				reinterpret_cast<const volatile uint8_t*>(&g_packageKeySlot);
			for (size_t i = 0; i < sizeof(kPackageKeySlotMagic); ++i) {
				if (slot[i] != static_cast<uint8_t>(kPackageKeySlotMagic[i])) return false;
			}
			uint32_t slotId = 0;
			for (int i = 0; i < 4; ++i)
				slotId |= static_cast<uint32_t>(slot[kPackageKeySlotIdOffset + i]) << (i * 8);
			if (slotId != id) return false;

			for (size_t i = 0; i < kKeySize; ++i) {
				out[i] = static_cast<uint8_t>(slot[kPackageKeySlotMaskedOffset + i] ^
				                              slot[kPackageKeySlotMaskOffset + i]);
			}
			return true;
		}

	} // namespace

	bool keyById(uint32_t id, uint8_t out[kKeySize]) {
		{
			std::lock_guard<std::mutex> lock(g_mutex);
			const auto it = g_keys.find(id);
			if (it != g_keys.end()) {
				std::memcpy(out, it->second.data(), kKeySize);
				return true;
			}
		}
		// The packaged runtime finds its per-package key here. The slot is
		// immutable once the image is loaded, so no lock is needed.
		if (id != kBuiltinKeyId && readSlotKey(id, out)) return true;
		if (id != kBuiltinKeyId) return false;
		decodeBuiltin(out);
		return true;
	}

	bool registerKey(uint32_t id, const uint8_t key[kKeySize]) {
		if (!key) return false;
		std::array<uint8_t, kKeySize> copy = {};
		std::memcpy(copy.data(), key, kKeySize);
		std::lock_guard<std::mutex> lock(g_mutex);
		g_keys[id] = copy;
		return true;
	}

	bool randomBytes(void* out, size_t size) {
		if (!out && size != 0) return false;
		if (size == 0) return true;

#if defined(VE_PLATFORM_WINDOWS)
		return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), static_cast<ULONG>(size),
		                       BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#else
		std::FILE* file = std::fopen("/dev/urandom", "rb");
		if (!file) return false;
		const size_t read = std::fread(out, 1, size, file);
		std::fclose(file);
		return read == size;
#endif
	}

} // namespace pak
} // namespace ve
