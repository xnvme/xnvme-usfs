# SPDX-FileCopyrightText: Simon A. F. Lund <os@safl.dk>
#
# SPDX-License-Identifier: MIT
#
# The xnvme usfs plugin for RocksDB's CMake build, which adds this directory when it is linked in as plugin/xnvme_usfs.
# Paths resolve through that link to the adapters' tree. libxnvme-usfs comes from an installed xnvme usfs, by pkg-config.
get_filename_component(XNVME_USFS_PLUGIN_DIR "${CMAKE_CURRENT_LIST_DIR}" REALPATH)
get_filename_component(XNVME_USFS_ADAPTERS_DIR "${XNVME_USFS_PLUGIN_DIR}/.." ABSOLUTE)

find_package(PkgConfig REQUIRED)
pkg_check_modules(XNVME_USFS REQUIRED xnvme-usfs)

set(xnvme_usfs_SOURCES xnvme_usfs_rocksdb.cc PARENT_SCOPE)
set(xnvme_usfs_INCLUDE_PATHS "${XNVME_USFS_ADAPTERS_DIR}/include" ${XNVME_USFS_INCLUDE_DIRS} PARENT_SCOPE)
# The libraries by their full paths, so the build's binaries find a prefix that is not the system's
set(xnvme_usfs_LIBS ${XNVME_USFS_LINK_LIBRARIES} PARENT_SCOPE)

# Built only when named, by make rocksdb: the static library carries the plugin
add_executable(xnvme_usfs_async_read_test EXCLUDE_FROM_ALL "${XNVME_USFS_PLUGIN_DIR}/async_read_test.cc")
target_link_libraries(xnvme_usfs_async_read_test rocksdb)
target_include_directories(xnvme_usfs_async_read_test PRIVATE "${XNVME_USFS_ADAPTERS_DIR}/include"
	${XNVME_USFS_INCLUDE_DIRS})
target_link_libraries(xnvme_usfs_async_read_test ${XNVME_USFS_LINK_LIBRARIES})
set_target_properties(xnvme_usfs_async_read_test PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
