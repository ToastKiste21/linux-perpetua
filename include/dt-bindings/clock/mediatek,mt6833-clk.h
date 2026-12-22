/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Device tree binding constants for the clocks of MediaTek MT6833
 *
 * The names follow MediaTek's Linux 4.14 kernel for MT6833. Only the clocks
 * MT6833 boards use so far are numbered; new ones are appended.
 */

#ifndef _DT_BINDINGS_CLOCK_MEDIATEK_MT6833_CLK_H
#define _DT_BINDINGS_CLOCK_MEDIATEK_MT6833_CLK_H

/* APMIXEDSYS */
#define CLK_APMIXED_MAINPLL		0
#define CLK_APMIXED_UNIVPLL		1
#define CLK_APMIXED_MSDCPLL		2
#define CLK_APMIXED_USBPLL		3
#define CLK_APMIXED_NR_CLK		4

/* TOPCKGEN */
#define CLK_TOP_UART_SEL		0
#define CLK_TOP_USB_TOP_SEL		1
#define CLK_TOP_UFS_SEL			2
#define CLK_TOP_MAINPLL_D4_D4		3
#define CLK_TOP_MAINPLL_D4_D8		4
#define CLK_TOP_MAINPLL_D5_D2		5
#define CLK_TOP_MAINPLL_D6_D2		6
#define CLK_TOP_UNIVPLL_D4_D4		7
#define CLK_TOP_UNIVPLL_D5_D2		8
#define CLK_TOP_UNIVPLL_D5_D4		9
#define CLK_TOP_UNIVPLL_D6_D4		10
#define CLK_TOP_UNIVPLL_D6_D8		11
#define CLK_TOP_MSDCPLL_D2		12
#define CLK_TOP_NR_CLK			13

/* INFRACFG_AO */
#define CLK_INFRA_UART0			0
#define CLK_INFRA_SSUSB			1
#define CLK_INFRA_UFS			2
#define CLK_INFRA_NR_CLK		3

#endif /* _DT_BINDINGS_CLOCK_MEDIATEK_MT6833_CLK_H */
