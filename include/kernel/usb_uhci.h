/* usb_uhci.h - UHCI (USB 1.1) 最小主机控制器 + HID boot 设备 */
#ifndef USB_UHCI_H
#define USB_UHCI_H

#include "types.h"

/* 初始化：PCI 扫描（class 0C/03/00）、控制器复位、帧列表、根端口、
 * 设备枚举（DEVICE/CONFIG 描述符、SET_ADDRESS、SET_CONFIGURATION、
 * SET_PROTOCOL/SET_IDLE）。无控制器时只打印一行日志后返回。 */
void usb_uhci_init(void);

/* 周期轮询：由 input_poll 调用，取出已完成的 interrupt IN TD，
 * 把 HID boot 报告送进 input.c 的 usb_kbd_push / usb_mouse_push。 */
void usb_uhci_poll(void);

/* 是否已初始化成功（有 UHCI 控制器并启动） */
int usb_uhci_ready(void);

#endif
