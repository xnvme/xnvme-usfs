// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include "error.hpp"

#include <cstring>
#include <pthread.h>

namespace xnvme_usfs {

//! A T for each thread, made on the thread's first Get(). A pthread key's destructor deletes it at the thread's exit,
//! which glibc runs after the destructors of all the thread's thread_local objects, so that those, in this library or
//! another, can still use it. A Get() after the deletion makes another T, which the key deletes in its next round.
//! exit() runs no key destructors, so the caller deletes the exiting thread's T with DeleteMine() from atexit().
template <typename T> class PerThread {
public:
	PerThread() {
		int err = pthread_key_create(&key, Delete);
		if (err) {
			Fail(err, "xnvme usfs: cannot create a pthread key: %s", strerror(err));
		}
	}
	PerThread(const PerThread &) = delete;
	PerThread &operator=(const PerThread &) = delete;

	T &Get() {
		auto mine = static_cast<T *>(pthread_getspecific(key));
		if (!mine) {
			mine = new T();
			pthread_setspecific(key, mine);
		}
		return *mine;
	}

	void DeleteMine() {
		auto mine = static_cast<T *>(pthread_getspecific(key));
		if (mine) {
			pthread_setspecific(key, nullptr);
			delete mine;
		}
	}

private:
	static void Delete(void *mine) {
		delete static_cast<T *>(mine);
	}

	pthread_key_t key;
};

} // namespace xnvme_usfs
