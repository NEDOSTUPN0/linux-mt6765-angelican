/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __LINUX_PHY_MTK_TPHY_H
#define __LINUX_PHY_MTK_TPHY_H

/*
 * phy_set_mode_ext() submodes of a USB2 port: route D+ and D- to the PMIC's
 * BC1.2 charger detection, or back to the PHY. The mode itself is not changed.
 */
#define MTK_TPHY_SUBMODE_BC11_ON	1
#define MTK_TPHY_SUBMODE_BC11_OFF	2

#endif
