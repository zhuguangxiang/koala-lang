#
# This file is part of the koala project with MIT License.
# Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
#

# The std and koala package trees (libs/std/dist, libs/koala/dist) are NOT
# installed by CMake: `wombat install` owns package installation and copies
# them into koala-<ver>/lib/ next to libkoala.so (std/ and koala/).
# install-debug.sh / install-release.sh run `wombat install std` and
# `wombat install koala` after the toolchain install. Third-party packages
# (koala-libs and user packages) go to lib/third-packages/ instead. The
# runtime searches lib/ before lib/third-packages/, so official packages
# always win over stale or third-party copies.

include(${PROJECT_SOURCE_DIR}/cmake/symlink.cmake)
