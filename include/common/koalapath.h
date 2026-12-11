/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_KOALAPATH_H_
#define _KOALA_KOALAPATH_H_

#ifdef __cplusplus
extern "C" {
#endif

/* Export KOALA_PATH unless the user's value already covers the needs:
 * user KOALA_PATH > current dir > <exe dir>/../lib (the standard library)
 * > <exe dir>/../lib/third-packages, where <exe dir> is the directory of the
 * running executable. Lets koala and koalac find the packages of an unpacked
 * tarball with no environment set up.
 */
void koala_setup_default_path(void);

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_KOALAPATH_H_ */
