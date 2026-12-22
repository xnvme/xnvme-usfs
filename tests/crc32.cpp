// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause
//
// Crc32 against the check values of CRC-32 and against the bit-at-a-time definition, at every length up to 300 bytes
// from each of eight alignments and over 1 MiB, and continued across two calls. Needs no drive and no server.
//
//   xnvme-test-usfs-crc32

#include "wire.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using namespace xnvme_usfs;

static int failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
			failures++;                                                                                                \
		}                                                                                                              \
	} while (0)

//! CRC-32 as its definition gives it, one bit at a time.
static uint32_t Reference(const uint8_t *data, size_t n) {
	uint32_t crc = ~0u;
	for (size_t i = 0; i < n; i++) {
		crc ^= data[i];
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

static uint32_t Of(const char *s) {
	return Crc32(reinterpret_cast<const uint8_t *>(s), strlen(s));
}

int main() {
	CHECK(Crc32(nullptr, 0) == 0);
	CHECK(Of("123456789") == 0xCBF43926u);
	CHECK(Of("The quick brown fox jumps over the lazy dog") == 0x414FA339u);

	std::mt19937 rng(1);
	std::vector<uint8_t> buf((1u << 20) + 8);
	for (auto &b : buf) {
		b = uint8_t(rng());
	}
	for (size_t at = 0; at < 8; at++) {
		for (size_t n = 0; n <= 300; n++) {
			CHECK(Crc32(buf.data() + at, n) == Reference(buf.data() + at, n));
		}
	}
	CHECK(Crc32(buf.data() + 3, 1u << 20) == Reference(buf.data() + 3, 1u << 20));
	for (size_t split : {0, 1, 7, 8, 9, 4096, 12345}) {
		CHECK(Crc32(buf.data() + split, 20000 - split, Crc32(buf.data(), split)) == Reference(buf.data(), 20000));
	}

	if (failures) {
		fprintf(stderr, "crc32: %d checks failed\n", failures);
		return 1;
	}
	printf("crc32: all checks passed\n");
	return 0;
}
