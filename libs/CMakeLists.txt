#
# This file is part of the koala project with MIT License.
# Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
#

# Install the std library tree (dist directory) verbatim under lib/, so the
# standard library sits next to libkoala.so, e.g. ~/.local/lib/koala-0.7/lib/std/.
# The official koala/* packages (libs/koala/dist) install the same way, landing
# in lib/koala/ next to lib/std/. Both are owned by the toolchain installer.
# Third-party packages (koala-libs and user packages) go to lib/third-packages/
# instead, installed by koala-libs' own install.sh. The runtime searches lib/
# before lib/third-packages/, so official packages always win over stale or
# third-party copies.
install(DIRECTORY ${PROJECT_SOURCE_DIR}/libs/std/dist/
    DESTINATION koala-${KOALA_VERSION_MAIN}/lib)

install(DIRECTORY ${PROJECT_SOURCE_DIR}/libs/koala/dist/
    DESTINATION koala-${KOALA_VERSION_MAIN}/lib)

include(${PROJECT_SOURCE_DIR}/cmake/symlink.cmake)
