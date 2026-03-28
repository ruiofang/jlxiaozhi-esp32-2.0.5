# 匠联未来ESP32S3

## 简介

<div align="center">
    <a href=""><b> xx </b></a>
    |
    <a href=""><b> Bilibili Demo </b></a>
</div>

匠联未来ESP32S3 是 基于小度音响改装而来，并参考立创·实战派所量身定制的小智AI，内置双麦克风、5W扬声器、温湿度传感器，2寸SPI屏，AXP173电源管理芯片，带有一个充电指示灯和RGB 指示灯和四个按钮，一个电源按钮，一个说话按钮，一个用户按钮，一个复位按钮。

## 配置、编译命令

**配置编译目标为 ESP32S3**

```bash
idf.py set-target esp32s3
```

**打开 menuconfig 并配置**

```bash
idf.py menuconfig
```

分别配置如下选项：

- `Xiaozhi Assistant` → `Board Type` → 选择 `匠联未来·ESP32-S3`

按 `S` 保存，按 `Q` 退出。

**编译**

```bash
idf.py build
```

**烧录**

```bash
idf.py flash
```

> [!TIP]
>
