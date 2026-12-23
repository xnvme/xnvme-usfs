// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause
//
// DecodeOpen() returns the OpenOptions that Encode() was given, for each of the eight, and fails with EINVAL for a
// bit that Encode() does not set. Needs no drive and no server.
//
//   xnvme-test-usfs-open

#include "error.hpp"
#include "protocol.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>

using namespace xnvme_usfs;

static int failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
			failures++;                                                                                                \
		}                                                                                                              \
	} while (0)

static int DecodeErrno(uint32_t bits) {
	try {
		DecodeOpen(bits);
	} catch (const Error &e) {
		return e.Code();
	}
	return 0;
}

int main() {
	uint32_t seen = 0;
	for (int i = 0; i < 8; i++) {
		OpenOptions opts;
		opts.create = i & 1;
		opts.truncate = i & 2;
		opts.exclusive = i & 4;
		auto bits = Encode(opts);
		seen |= 1u << bits;
		auto back = DecodeOpen(bits);
		CHECK(back.create == opts.create && back.truncate == opts.truncate && back.exclusive == opts.exclusive);
	}
	// Eight distinct encodings, in the three bits that DecodeOpen() takes
	CHECK(seen == 0xff);
	for (int bit = 3; bit < 32; bit++) {
		CHECK(DecodeErrno(1u << bit) == EINVAL);
	}
	CHECK(DecodeErrno(Encode(OpenOptions{true, true, true}) | 0x80000000u) == EINVAL);

	if (failures) {
		fprintf(stderr, "open: %d failed\n", failures);
		return 1;
	}
	printf("open: ok\n");
	return 0;
}
