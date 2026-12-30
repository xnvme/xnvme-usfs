// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause
//
// PacedWait on waits of a fixed 5 ms, which a flush resembles: it returns only once the wait is done, and once its
// estimates have settled, the thread spends under 35% of each wait on the CPU. Polling after a sleep of half the
// average duration spends about half. A long first wait does not make the short ones after it long. Needs no drive and no server.
//
//   xnvme-test-usfs-pace

#include "layout.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>

using namespace xnvme_usfs;

static int failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                               \
		if (!(cond)) {                                                                                                 \
			fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                 \
			failures++;                                                                                                \
		}                                                                                                              \
	} while (0)

static double ThreadCpuSeconds() {
	timespec ts;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
	return double(ts.tv_sec) + double(ts.tv_nsec) / 1e9;
}

int main() {
	using steady = std::chrono::steady_clock;
	constexpr auto WAIT = std::chrono::milliseconds(5);
	constexpr int SETTLE = 200;
	constexpr int MEASURED = 100;
	steady::time_point until;
	auto done = [](void *arg) { return steady::now() >= *static_cast<steady::time_point *>(arg); };

	double cpu = 0;
	double wall = 0;
	bool early = false;
	for (int i = 0; i < SETTLE + MEASURED; i++) {
		auto start = steady::now();
		until = start + WAIT;
		double before = ThreadCpuSeconds();
		PacedWait(FINISH_CLASS, done, &until);
		auto end = steady::now();
		early = early || end < until;
		if (i >= SETTLE) {
			cpu += ThreadCpuSeconds() - before;
			wall += std::chrono::duration<double>(end - start).count();
		}
	}
	CHECK(!early);

	// Waits of a read's class, of which this thread had none: one of 100 ms, then 50 of 0.2 ms
	until = steady::now() + std::chrono::milliseconds(100);
	PacedWait(0, done, &until);
	auto start = steady::now();
	for (int i = 0; i < 50; i++) {
		until = steady::now() + std::chrono::microseconds(200);
		PacedWait(0, done, &until);
	}
	CHECK(steady::now() - start < std::chrono::milliseconds(500));
	CHECK(cpu < 0.35 * wall);

	if (failures) {
		fprintf(stderr, "pace: %d checks failed, the thread was on the CPU for %.0f%% of the waits\n", failures,
		        100 * cpu / wall);
		return 1;
	}
	printf("pace: all checks passed, the thread was on the CPU for %.0f%% of the waits\n", 100 * cpu / wall);
	return 0;
}
