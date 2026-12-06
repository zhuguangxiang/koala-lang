/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 */

#ifndef _KOALA_CO_MUTEX_H_
#define _KOALA_CO_MUTEX_H_

#include "object.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Mutex type of std/co, defined in mutex.c; registered by co_native_lib_init */
extern TypeObject mutex_type;

#ifdef __cplusplus
}
#endif

#endif /* _KOALA_CO_MUTEX_H_ */