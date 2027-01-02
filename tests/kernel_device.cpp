// SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
//
// SPDX-License-Identifier: BSD-3-Clause
//
// KernelDevice: the device that the kernel's nvme driver has for a member named by its PCI address, found in
// directories made as sysfs has them. Needs no drive and no server.
//
//   xnvme-test-usfs-kernel-device

#include "error.hpp"
#include "layout.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

using namespace xnvme_usfs;

static int failures;

static void Expect(const std::string &root, const std::string &name, bool character, const std::string &want) {
	std::string got;
	try {
		got = KernelDevice(name, character, root);
	} catch (Error &err) {
		got = err.Code() == ENXIO ? "ENXIO" : err.what();
	}
	if (got != want) {
		fprintf(stderr, "'%s' gives '%s', not '%s'\n", name.c_str(), got.c_str(), want.c_str());
		failures++;
	}
}

int main() {
	char root[] = "/tmp/xnvme-usfs-kernel-device.XXXXXX";
	if (!mkdtemp(root)) {
		perror("mkdtemp");
		return 1;
	}
	auto add = [&](const std::string &entry, int nsid) {
		auto directory = std::string(root) + "/" + entry;
		std::filesystem::create_directories(directory);
		std::ofstream(directory + "/nsid") << nsid << "\n";
	};
	add("0000:01:00.0/nvme/nvme3/nvme3n1", 1);
	add("0000:01:00.0/nvme/nvme3/ng3n1", 1);
	add("0000:01:00.0/nvme/nvme3/hwmon1", 1);
	// The second namespace has the first number
	add("0000:02:00.0/nvme/nvme4/nvme4n1", 2);
	add("0000:02:00.0/nvme/nvme4/nvme4n2", 1);
	// Two paths to one drive
	add("0000:03:00.0/nvme/nvme5/nvme5c5n1", 1);
	add("0000:04:00.0/nvme/nvme6/nvme5c6n1", 1);
	add("0000:05:00.0/nvme/nvme7/nvme7n1", 2);
	std::filesystem::create_directories(std::string(root) + "/0000:06:00.0");
	add("10000:e1:00.0/nvme/nvme12/nvme12n1", 1);

	Expect(root, "0000:01:00.0", false, "/dev/nvme3n1");
	Expect(root, "0000:01:00.0", true, "/dev/ng3n1");
	Expect(root, "0000:02:00.0", false, "/dev/nvme4n2");
	Expect(root, "0000:03:00.0", false, "/dev/nvme5n1");
	Expect(root, "0000:04:00.0", true, "/dev/ng5n1");
	Expect(root, "10000:e1:00.0", false, "/dev/nvme12n1");
	// No namespace 1, another driver, and no such controller
	Expect(root, "0000:05:00.0", false, "ENXIO");
	Expect(root, "0000:06:00.0", false, "ENXIO");
	Expect(root, "0000:07:00.0", false, "ENXIO");
	// Names that are not PCI addresses
	for (auto name : {"/dev/nvme0n1", "/dev/ng0n1", "0000:01:00.0x", "0000:01:00", "nvme0n1", ""}) {
		Expect(root, name, false, name);
	}
	std::filesystem::remove_all(root);
	if (failures) {
		return 1;
	}
	printf("xnvme-test-usfs-kernel-device: ok\n");
	return 0;
}
