/* SPDX-License-Identifier: GPL-2.0 */
#pragma once
struct device *wsx_identity_open(struct device *carrier);
void wsx_identity_retire(void);
bool wsx_identity_released(void);
