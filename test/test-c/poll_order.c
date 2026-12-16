/*
 * This file is part of the koala project with MIT License.
 * Copyright (c) zhuguangxiang <zhuguangxiang@gmail.com>.
 *
 * Issue 160: compiled with -O2 -S only (never linked). check_poll_order.cmake
 * checks that both plain stores survive and stay on their side of the poll.
 */

#include "runtime/safepoint.h"

int poll_order_g;

void poll_order_f(void)
{
    poll_order_g = 1;
    kl_safepoint_poll();
    poll_order_g = 2;
}
