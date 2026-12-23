// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause
//
// PerThread, which holds each thread's queues: the destructor of a thread_local made before the thread's first Get()
// finds the thread's T still there, a Get() from a pthread key's destructor makes a T that is deleted too, and every T
// made is deleted. Needs no drive and no server.
//
//   xnvme-test-usfs-per-thread

#include "per_thread.hpp"

#include <atomic>
#include <cstdio>
#include <pthread.h>
#include <thread>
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

static std::atomic<int> made {0};
static std::atomic<int> deleted {0};
static std::atomic<int> seen {0};

struct Counted {
	int mark = 0;
	Counted() {
		made++;
	}
	~Counted() {
		deleted++;
	}
};

static PerThread<Counted> &Each() {
	static auto each = new PerThread<Counted>();
	return *each;
}

// As write_behind.cpp's list of writes: made before the thread's first Get(), and using it in its destructor
struct Probe {
	bool armed = false;
	~Probe() {
		if (armed) {
			seen += Each().Get().mark == 7;
		}
	}
};
static thread_local Probe probe;

static pthread_key_t later;

int main() {
	// Made before Each()'s key, so that the key of PerThread runs its destructor first, in the same round
	Each();
	pthread_key_create(&later, [](void *) { Each().Get().mark = 1; });

	std::vector<std::thread> threads;
	for (int i = 0; i < 8; i++) {
		threads.emplace_back([] {
			probe.armed = true;
			Each().Get().mark = 7;
		});
	}
	for (auto &t : threads) {
		t.join();
	}
	CHECK(seen == 8);
	CHECK(made == 8 && deleted == 8);

	// A Get() from a key destructor that runs after PerThread's makes a T, which the next round deletes
	made = deleted = 0;
	std::thread([] {
		Each().Get();
		pthread_setspecific(later, &later);
	}).join();
	CHECK(made == 2 && deleted == 2);

	// DeleteMine() deletes the calling thread's T, and a Get() after it makes another
	made = deleted = 0;
	Each().Get().mark = 3;
	Each().DeleteMine();
	CHECK(deleted == 1);
	CHECK(Each().Get().mark == 0 && made == 2);
	Each().DeleteMine();
	Each().DeleteMine();
	CHECK(deleted == 2);

	if (failures) {
		fprintf(stderr, "per-thread: %d failed\n", failures);
		return 1;
	}
	printf("per-thread: ok\n");
	return 0;
}
