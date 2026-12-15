# Fygo 可组合主板

使用标准 Q35 或 i440fx 机型。板载芯片和 PCI 接线由管理端根据主板定义生成。
单独运行时可从以下最小配置开始，按需增加标准 USB 存储设备。

```sh
qemu-system-x86_64 -machine pc-q35-11.0,sata=off,usb=off \
  -nodefaults -display none -device qemu-xhci,id=xhci,addr=14.0
```

未提供介质时 USB 接口空闲。模拟器不包含脚本、文件系统镜像或执行脚本的逻辑。
PC 机型通过 fygo-sio、fygo-hwm 和 fygo-pm1 预留 I/O，通过 fygo-gpio-page
及 fygo-gpio-page1 到 fygo-gpio-page63 分别预留各个 MMIO 页。地址与外部设备的参数必须一致。RTC 闹钟通过机器的 rtc-alarm 查询。
