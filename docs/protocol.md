# CH552 USB-SPI 桥 — 上位机接口文档

协议版本：1.0。固件版本请用 `CMD_GET_INFO`（或 EP0 状态查询）读取，
本文不再记录具体固件号。新增能力一律通过 `CMD_GET_CAPS` 的位表示，
不改变协议版本。

本文是板端固件与上位机之间的完整接口说明。按本文实现即可在 Linux
（libusb）和 Windows（WinUSB/libusbK）上驱动该设备。

---

## 1. 设备枚举

| 项目 | 值 |
|---|---|
| `idVendor` | `0x1A86` |
| `idProduct` | `0x5507` |
| `bcdUSB` | `0x0210`（BOS 在 2.10 及以上才会被主机请求） |
| `bcdDevice` | `0x0100` |
| 配置数 / 接口数 | 1 / 1 |
| 接口 0 | `bInterfaceClass = 0xFF`（厂商自定义） |
| 端点 `0x82` | Bulk IN，`wMaxPacketSize = 64` |
| 端点 `0x03` | Bulk OUT，`wMaxPacketSize = 64` |

桥人格（P3.3 高/悬空）没有 HID/CDC 之类的复合接口，所以不会被系统驱动
占用。P3.3 为低时是例外：它枚举成标准 CDC-ACM 设备（PID `0x5508`），
由系统串口驱动绑定，见 1.3。

### 1.1 Linux

无需驱动。通过 libusb 打开即可：

```c
libusb_device_handle *h;
libusb_open(dev, &h);
libusb_claim_interface(h, 0);
```

仓库里带了一条 udev 规则（`host/99-ch552-spi.rules`，给 `plugdev` 组
读写权限）：

```bash
sudo cp host/99-ch552-spi.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules && sudo udevadm trigger
```

规则内容：

```
SUBSYSTEM=="usb", ATTR{idVendor}=="1a86", ATTR{idProduct}=="5507", \
    MODE="0660", GROUP="plugdev"
```

### 1.2 Windows（MS OS 2.0 免驱）

桥模式带 **MS OS 2.0** 描述符，Windows 10/11 会自动给接口 0 加载
`winusb.sys`，**不需要 Zadig**。机制是：`bcdUSB = 0x0210`，
`GET_DESCRIPTOR(BOS)` 返回一个 MS OS 2.0 平台能力描述符
（UUID `{D8DD60DF-4589-4CC7-9CD2-659D9E648A9F}`，`bMS_VendorCode = 0x01`），
Windows 随后取描述符集：

| 字段 | 值 |
|---|---|
| `bmRequestType` | `0xC0`（IN，vendor，device） |
| `bRequest` | `0x01` |
| `wValue` | `0` |
| `wIndex` | `7`（MS OS 2.0 描述符集） |
| `wLength` | `30`（描述符集总长） |

桥是**单接口、非复合设备**（`bDeviceClass = 0xFF`），所以描述符集按规范取
最简形式：集合头(10) + Compatible ID(20) = 30 字节，Compatible ID 为
`"WINUSB"`，作用于整个设备。

（配置子集 / 功能子集只用于 `usbccgp.sys` 管理的复合设备。之前把设备
描述成 `bDeviceClass = 0x00` 又给了子集，Windows 会先报 Code 43，子集
长度再错一点就变成 Code 28。）

Linux 完全忽略这些描述符。

Windows 7/8 不认 MS OS 2.0，或者设备管理器里出现黄色感叹号时，再退回
**Zadig** 把接口 0 绑定到 WinUSB（或 libusbK），或自行提供 INF
（`USB\VID_1A86&PID_5507&MI_00`）指向 `winusb.sys`。

CDC 人格（PID `0x5508`）不提供 BOS —— 它必须留给 `usbser.sys`。

---

### 1.3 串口模式（默认编入，`make CDC=0` 可排除）

固件在 **P3.3 为低**时枚举成 **CDC-ACM 串口**（PID `0x5508`）。此时
**不使用本文档的 bulk 协议**：主机侧串口数据经 USB bulk 端点与 UART1
（P1.6 = RXD1，P1.7 = TXD1）互转，属于标准 CDC 类设备。
P3.3 为高（或悬空，内部上拉）时仍是本文描述的桥（`0x5507`）。

## 2. 传输模型

上位机通过两个 bulk 端点和一个设备状态机通信：

| 方向 | 端点 | 用途 |
|---|---|---|
| 主机 → 设备 | `0x03` (OUT) | 命令帧、写数据帧 |
| 设备 → 主机 | `0x82` (IN) | 状态回包、读数据帧 |

* 每个 USB 帧最多 **64 字节**。
* 两个端点内部都是**双缓冲**（各 128 字节），所以命令可以连续下发，
  不必等待前一条的回复。
* 所有多字节字段均为**小端**（低字节在前）。

### 2.1 命令帧格式

```
偏移  长度   字段
 0     1    cmd
 1     1    len          len + 2 <= 64
 2    len   payload
```

### 2.2 回包格式

```
偏移  长度   字段
 0     1    status       0x00 = 成功
 1     n    data         长度由具体命令决定
```

`status` 取值：

| 值 | 名称 | 含义 |
|---|---|---|
| `0x00` | `ST_OK` | 成功 |
| `0x01` | `ST_ERR` | 一般错误 |
| `0x02` | `ST_BUSY` | 外设忙 |
| `0x03` | `ST_PARAM` | 参数错误 |
| `0x04` | `ST_LEN` | 帧长度与协议不符 |
| `0x05` | `ST_TIMEOUT` | 主机停止收发数据，流式传输中止 |
| `0xFF` | `ST_UNKNOWN` | 未知命令 |

> **重要**：命令分两类——
> * **有回包**的命令：主机必须读回包，否则后续读操作会错位。
> * **无回包**的命令（写数据、CS 控制）：主机不读回包。这类命令
>   以「主机的下一次 OUT 传输被接受」作为完成标志，能显著降低
>   页编程循环的往返次数。

### 2.3 固件状态查询（EP0 厂商请求，可选）

> EP0 上共有两个厂商请求：`bRequest=0x01`（MS OS 2.0 描述符，见 1.1）和
> `bRequest=0x42`（下面这个状态查询）。两者互不影响。

除了 bulk 通道，设备还实现了一个**走 EP0 的厂商请求**，用来在不依赖
bulk 端点的情况下确认固件版本和端点寄存器状态。上位机排查问题时很有用。

| 字段 | 值 |
|---|---|
| `bmRequestType` | `0xC0`（IN，vendor，device） |
| `bRequest` | `0x42` |
| `wValue` / `wIndex` | `0` / `0` |
| `wLength` | 32（前 16 字节是稳定部分，可只读 16）；最多 64 |

返回长度 = 主机 `wLength`（上限 64）。默认请求 32 字节，前 32 字节与
旧固件逐字节一致；多要的部分用来读延迟计数和芯片唯一 ID：

| 偏移 | 内容 |
|---|---|
| 0..2 | `'C' 'S' 'P'` |
| 3 | 协议版本 |
| 4 / 5 | 固件 major / minor |
| 6 | `UEP2_3_MOD` |
| 7 | `UEP2_CTRL` |
| 8 | `UEP3_CTRL` |
| 9 | `UEP3_DMA_L` |
| 10 | `ep3_frame_ready` |
| 11 | `rx_half` |
| 12 | `in_half`(bit0) / `in_armed`(bit1) / `in_pre_len`(bit2) |
| 13 | `USB_CTRL` |
| 14 | `UDEV_CTRL` |
| 15 | `ep3_had_frame` |
| 16 | `ep3_frame_len` |
| 17 | `reply_len` |
| 18 | `reply_off` |
| 19 | `in_pre_len` |
| 20 | 最近一次 OUT 的 `USB_RX_LEN` |
| 21..22 | 主循环 tick（小端 16 位） |
| 23 | USB 中断计数 |
| 24 / 25 / 26 | EP3 OUT / EP2 IN / EP0 SETUP 计数 |
| 27 | 最近处理的命令码 |
| 28 | 主循环阶段（0=空闲，1=处理命令中，2=命令返回后） |
| 29..31 | 保留（CDC 人格：EP0 OUT 次数 / EP0 IN 次数 / 最近 OUT 长度） |
| 32..54 | `make DIAG_LATENCY=1`：延迟计数（默认 0）；CDC 人格 32 = `RESET_KEEP` 面包屑 |
| 55..59 | **芯片唯一 ID**（出厂 40 位，见下） |
| 60..63 | 保留（CDC 人格：最近 EP0 请求 / 类型 / STALL 次数 / SETUP 次数） |

唯一 ID 来自代码区 `0x3FFA–0x3FFF`（`0x3FFB` 为保留字节），顺序为
`3FFA, 3FFC, 3FFD, 3FFE, 3FFF`，主机按 10 位十六进制显示。它是**每颗芯片
独有**的，用来在多台设备同时连接时选择目标：

```python
raw = dev.ctrl_transfer(0xC0, 0x42, 0, 0, 64, 1000)
uid = raw[55:60].hex()          # 例如 "3f8a1c22b4"
```

更早的固件如果没有扩展状态回包，只返回 32 字节，读不到这个字段
（`len(raw) < 60`）。

固件不支持该请求时会 STALL。旧版本固件（没有这个请求）也会 STALL，
因此可以拿它区分"固件太旧"和"接线/硬件问题"。

**用法**：如果 bulk 命令没有响应，先读这个请求。

* `tick` 在增长 → 主循环正常，看 `阶段/命令码` 定位卡住的命令
* `tick` 不动而 `中断计数` 在涨 → 主循环被中断饿死
* 请求直接 STALL → 芯片里不是当前固件

---

## 3. 命令一览

| cmd | 名称 | payload | 回包 |
|---|---|---|---|
| `0x01` | `CMD_PING` | — | 5 字节 |
| `0x02` | `CMD_GET_INFO` | — | 10 字节 |
| `0x03` | `CMD_GET_CAPS` | — | 16 字节 |
| `0x04` | `CMD_SET_SPI_CFG` | `[div][mode3]` | 1 字节 |
| `0x05` | `CMD_GET_SPI_CFG` | — | 3 字节 |
| `0x08` | `CMD_CS` | `[level]` | 无 |
| `0x10` | `CMD_SPI_WRITE` | `[data…]` | 无 |
| `0x11` | `CMD_SPI_XFER` | `[data…]` | `len+1` 字节 |
| `0x12` | `CMD_SPI_READ` | `[n]` | `n+1` 字节 |
| `0x20` | `CMD_STREAM_WRITE` | 流描述符 | 1 字节 |
| `0x21` | `CMD_STREAM_READ` | 流描述符 | 数据 + 1 字节 |
| `0x22` | `CMD_STREAM_XFER` | 流描述符 | 数据 + 1 字节 |
| `0x23` | `CMD_NOR_PROGRAM` | `[addr24][len24]` + 数据 | 4 字节 |
| `0x24` | `CMD_NOR_ERASE` | `[addr24][len24]` | 4 字节 |
| `0x25` | `CMD_NAND_SET_CFG` | `[page16][oob16][flags]` | 1 字节 |
| `0x26` | `CMD_NAND_READ_PAGES` | `[page24][npages16]` | 数据 + 1 字节 |
| `0x27` | `CMD_NAND_PROGRAM_PAGES` | `[page24][npages16]` + 数据 | 4 字节 |
| `0x30` | `CMD_GPIO_WRITE` | `[pin][value]`（0=WP, 1=HOLD） | 1 字节 |
| `0x31` | `CMD_GPIO_READ` | `[pin]` | 2 字节 |
| `0x50` | `CMD_I2C_PROBE` | — | 2 字节 |
| `0x51` | `CMD_I2C_CFG` | `[dev7][addr_bytes][page][blk_bits]` | 1 字节 |
| `0x52` | `CMD_I2C_READ` | `[addr32][len32]` | 数据 + 1 字节 |
| `0x53` | `CMD_I2C_WRITE` | `[addr32][len32]` + 数据 | 4 字节 |

---

## 4. 命令详解

### 4.1 `CMD_PING` (0x01)

链路自检。

* 请求：`01 00`
* 回包：`status, 'C', 'S', 'P', version`

```
00 43 53 50 01        status=0, "CSP", 协议版本 1
```

### 4.2 `CMD_GET_INFO` (0x02)

* 回包 10 字节：

```
[0] status
[1] idVendor 低字节    0x86
[2] idVendor 高字节    0x1A
[3] idProduct 低字节   0x07
[4] idProduct 高字节   0x55
[5] 固件版本 major
[6] 固件版本 minor
[7] SPI 模式：0 = mode0，1 = mode3
[8] SPI 分频：SCK = Fsys / 该值
[9] 保留
```

### 4.3 `CMD_GET_CAPS` (0x03)

* 回包 16 字节：

```
[0] status
[1] capability 低字节
[2] capability 高字节
[3] 最大帧长（64）
[4] 最大前缀字节数（8）
[5] 协议版本
[6..15] 保留（0）
```

capability 位：

| 位 | 含义 |
|---|---|
| `0x0001` | 支持 `CMD_STREAM_*` |
| `0x0002` | 支持软件片选 |
| `0x0004` | bulk 端点双缓冲 |
| `0x0008` | 支持 `CMD_SPI_XFER` / `CMD_SPI_READ` |
| `0x0010` | 支持运行时修改 SPI 分频/模式 |
| `0x0020` | 支持 GPIO 命令 |
| `0x0040` | 支持 `CMD_NOR_PROGRAM` / `CMD_NOR_ERASE` |
| `0x0080` | 支持 `CMD_NAND_*` 加速命令 |
| `0x0100` | 支持 `CMD_NOR_ERASE` |
| `0x0200` | 支持 `CMD_I2C_*`（座子里的 24Cxx EEPROM） |

### 4.4 `CMD_SET_SPI_CFG` (0x04)

设置 SPI 时钟与模式。

* payload：`[div][mode3]`
  * `div`：SPI0 分频系数，**`SCK = Fsys / div`**。最小有效值 2（即 Fsys/2）。
    固件默认 `Fsys = 24 MHz`，此时常用值：

    | div | SCK |
    |---|---|
    | 2 | 12 MHz |
    | 4 | 6 MHz（默认） |
    | 8 | 3 MHz |
    | 16 | 1.5 MHz |
    | 32 | 750 kHz |

    如果固件改为 12 MHz 主频（3.3 V 供电时需要），上表整体除以 2。
  * `mode3`：0 = SPI mode 0（SCK 空闲低），1 = SPI mode 3（SCK 空闲高）。
    硬件只支持 mode 0 和 mode 3（CH552 SPI 主机固定上升沿采样）。
    mode 1/2 不支持。
* 位序固定为 MSB first。
* 注意：该命令会重新初始化 SPI 引脚，若当前 CS 被拉低会被释放。
* 回包：1 字节 `status`（`ST_OK` / `ST_PARAM`）。只表示参数合法，
  不表示时钟已稳定（硬件分频立即生效）。

推荐上电后先执行一次 `SET_SPI_CFG(4, 0)`，或在识别到 Flash 后再提速。

### 4.5 `CMD_GET_SPI_CFG` (0x05)

* 回包 3 字节：`status, div, mode3`

### 4.6 `CMD_CS` (0x08)

控制片选。**无回包**。

* payload：`[level]`
  * `0`：拉低 CS（选中）
  * `1`：释放 CS（高）
* CS 是软件 GPIO，可在多条命令之间保持低电平。
* `CMD_STREAM_*` 的行为：
  * 如果主机已经用 `CMD_CS 0` 拉低了 CS，流式命令**不会**改变 CS；
  * 否则流式命令自己拉低，并在结束时释放。

### 4.7 `CMD_SPI_WRITE` (0x10)

把 payload 原样从 MOSI 移出，忽略 MISO。**无回包**。

* payload：`[data…]`，最多 62 字节。
* 适合短命令，例如写使能（配 `CMD_CS` 使用）。

### 4.8 `CMD_SPI_XFER` (0x11)

全双工交换。

* payload：`[data…]`，最多 62 字节。
* 回包：`len+1` 字节，`[status][MISO 数据…]`，与请求字节一一对应。

### 4.9 `CMD_SPI_READ` (0x12)

只读。设备在 MOSI 上发送 `0xFF`（产生时钟），把 MISO 收回来。

* payload：`[n]`，`1 ≤ n ≤ 62`
* 回包：`n+1` 字节，`[status][数据…]`

### 4.10 流式命令（性能路径）

`CMD_STREAM_WRITE` / `CMD_STREAM_READ` / `CMD_STREAM_XFER` 用于大块数据。
一条命令即可完成「片选 → 发命令/地址 → 传一整页 → 释放片选」。

#### 请求

```
偏移  长度  字段
 0     1   cmd           0x20 / 0x21 / 0x22
 1     1   len           4 + pre_len
 2     3   count         数据字节数（小端 24 位，最大 16 MB）
 5     1   pre_len       前缀字节数（0..8）
 6   pre_len   pre       先移出的字节（命令码 + 地址等）
```

例：NOR 页编程（256 字节，地址 0x000123，命令 `02`）

```
20 08 00 01 00 04 02 00 01 23
```

含义：`CMD_STREAM_WRITE`，后面跟 0x100 = 256 字节数据，先发送
`02 00 01 23`（页编程命令 + 24 位地址）。

随后主机连续发送 4 个 64 字节的 OUT 帧（共 256 字节）。设备在收到
最后一个字节后释放 CS，并回一个状态字节。

例：NOR 读（256 字节，地址 0x000123，命令 `03`）

```
21 08 00 01 00 04 03 00 01 23
```

随后主机从 IN 端点读 256 字节，再读 1 字节状态。

#### 数据阶段

| 命令 | 数据方向 | 主机动作 |
|---|---|---|
| `CMD_STREAM_WRITE` | 主机 → 设备 | 依次写 `ceil(count/64)` 个 OUT 帧 |
| `CMD_STREAM_READ` | 设备 → 主机 | 依次读 `ceil(count/64)` 个 IN 帧 |
| `CMD_STREAM_XFER` | 双向 | 写 `count` 字节的同时读回 `count` 字节 |

#### 回包

* 数据阶段结束后设备返回 **1 字节状态**。
* `CMD_STREAM_WRITE` 没有数据回包，只有这个状态字节。
* `CMD_STREAM_READ` / `CMD_STREAM_XFER`：先读 `count` 字节数据，再读
  1 字节状态。
* `count = 0` 时只有状态字节，可用于「只发前缀」的场景（见 6.1）。

#### 片选行为

* 若 CS 已经由 `CMD_CS 0` 拉低，流式命令不会改动它（便于多阶段时序）。
* 否则命令开始时拉低，结束时释放。

### 4.11 `CMD_GPIO_WRITE` (0x30)

控制辅助 GPIO。

* payload：`[pin][value]`
  * `pin`：引脚索引，映射由固件的 `board.h` 决定。默认布局：

    | 索引 | 引脚 | 接 Flash | 默认 |
    |---|---|---|---|
    | 0 | `P3.2` | `/WP` | 高（可写） |
    | 1 | `P3.4` | `/HOLD` | 高（正常） |
    | 2/3 | — | 未使用 | — |

  * `value`：`0` = 拉低（有效），`1` = 非有效电平
* 默认驱动方式为推挽，`value=1` 会**主动输出高电平**；如果 `board.h` 里
  把该槽位改成 `BOARD_GPIO_OD`，则 `value=1` 为高阻（依赖外部上拉）。
* 上电时固件已把所有槽位驱到高电平，所以不操作时 Flash 处于可写、可
  响应状态。
* 回包：1 字节 `status`（`ST_OK` / `ST_PARAM`，索引不存在时返回后者）。

### 4.12 `CMD_GPIO_READ` (0x31)

* payload：`[pin]`
* 回包：`[status][level]`，`level` 为该引脚当前电平（0/1）

### 4.13 固件加速命令（NOR / NAND）

`CMD_STREAM_*` 是通用路径：主机逐页发命令，设备只负责搬运。代价是每页
3~5 次 USB 往返（WREN、PP、轮询状态），在 USB 全速下这是写速的主要瓶颈。

下面这组命令把**每页的控制循环搬进设备**：主机一次命令 + 一整块数据，
设备内部自己完成 WREN / 编程 / 等就绪 / 地址递增。所有命令都自己驱动
CS，**不能和 `CMD_CS` 混用**（CS 已被拉低时返回 `ST_BUSY`）。

> **字节序**：命令 payload 里的所有多字节字段（addr / len / count / page /
> npages）一律**小端**。只有 SPI 前缀字节（真正移给 Flash 的命令码和地址）
> 才按器件要求排列 —— NOR 的 24 位地址是 MSB first，这一点由主机负责，
> 固件只负责原样移出。

#### 通用回包格式

除 `CMD_NAND_READ_PAGES` 外，加速命令回 **4 字节**：

```
[0] status
[1..3] done（小端 24 位）
```

`done` 是**已经完成**的单位数（NOR 编程=字节，NOR 擦除=扇区，NAND 编程=
页）。出错时主机据此知道断在哪里。

> 如果 Flash 根本没有开始操作（`/WP` 为低、块被保护、没有芯片），忙位不会
> 置起，加速命令返回 `ST_ERR` 而不是假装成功。NOR 没有 E/P_FAIL 之类的
> 失败位，这一点尤其重要。

#### `CMD_NOR_PROGRAM` (0x23)

```
payload : [addr0][addr1][addr2][len0][len1][len2]
数据    : len 字节（原始数据帧，和 CMD_STREAM_WRITE 一样）
回包    : 4 字节，done = 已编程字节数
```

设备按 256 B 页切分（不跨页），每页执行 `WREN(06)` → `PP(02)` →
轮询 `RDSR(05)` 的 WIP。地址可以是任意值，页边界落在 USB 帧中间也能
正确处理。

#### `CMD_NOR_ERASE` (0x24)

```
payload : [addr24][len24]
回包    : 4 字节，done = 已擦除扇区数
```

`addr` 和 `len` 都必须 4 KiB 对齐。每扇区 `WREN(06)` → `SE(20)` → 等 WIP。

#### `CMD_NAND_SET_CFG` (0x25)

```
payload : [page_lo][page_hi][oob_lo][oob_hi][flags]
回包    : 1 字节
```

| 字段 | 说明 |
|---|---|
| `page` | 主区大小（16 位），256..4096，默认 2048 |
| `oob` | 备用区大小（16 位），0..512，默认 64 |
| `flags` | bit0=1 时 READ FROM CACHE 用 `0Bh`（多 1 个 dummy），否则 `03h` |

> **ECC**：固件对 OOB 完全透明，原样搬运。
> * **片上 ECC**：先用 `SET FEATURE (1F B0)` 打开 ECC_EN（走
>   `CMD_STREAM_WRITE`，prefix=`1F B0 xx`，count=0），然后每页写
>   `page+oob` 字节，OOB 填 `0xFF` 让芯片自己填 ECC。
> * **手动 OOB**：主机自己算 ECC，把结果放进 OOB 一起写。

#### `CMD_NAND_READ_PAGES` (0x26)

```
payload : [page0][page1][page2][npages_lo][npages_hi]
回包    : npages * (page + oob) 字节数据，最后 1 字节 status
```

每页：`PAGE READ(13)` + 24 位页地址 → 轮询 `GET FEATURE(0F C0)` 的
OIP → `READ FROM CACHE(03/0B)` 从列地址 0 读出整页（主区 + OOB）。
遇到 E_FAIL/P_FAIL 立即停止。

> **dummy 字节**：DS35M1GA 的 `READ FROM CACHE` 是「命令 + 2 字节列地址 +
> **1 个 dummy 字节** + 数据」，`READ ID(9F)` 是「命令 + **1 dummy** + ID」；
> 这些由固件/主机按器件处理，协议层不感知。
> `PROGRAM LOAD(02)` 则是「命令 + 2 字节列地址 + 数据」，没有 dummy。

> **块保护**：DS35M1GA 上电后 `A0h`（Block Lock）= `0x38`，即 BP2:0=111
> 全片锁定，此时擦除/编程会立即返回 E_FAIL/P_FAIL。主机必须先
> `SET FEATURE A0h = 0x00` 解锁（该寄存器非易失，复位后仍可能保持锁定）。

#### `CMD_NAND_PROGRAM_PAGES` (0x27)

```
payload : [page24][npages16]
数据    : npages * (page + oob) 字节
回包    : 4 字节，done = 成功写入的页数
```

每页：`WREN(06)` → `PROGRAM LOAD(02)` + 列地址 0 + 数据 →
`PROGRAM EXECUTE(10)` + 24 位页地址 → 轮询 OIP，并检查 E_FAIL/P_FAIL。
坏块由主机根据 `done` 和状态寄存器决定跳过策略。

> NAND 的块擦除仍然走通用路径：`CMD_STREAM_WRITE`，prefix=`D8 + 24 位
> 页地址`，count=0。`CMD_NOR_ERASE` 只发 NOR 的 `20h`，不能用于 NAND。

---

### 4.14 24Cxx I2C EEPROM 命令（`0x50`–`0x53`）

25 系列（SPI）和 24 系列（I2C）共用同一个 8-pin 座子。这组命令把 SPI 的
MOSI/SCK 两个引脚临时切换成 **SDA=P1.5 / SCL=P1.7**（开漏 + CH552 内部
上拉），地址脚 A2/A1/A0 由 **P3.2 / P1.6 / P1.4** 驱动，WP 由 **P3.4**
驱动（写操作时拉低）。命令执行完会把引脚交还给 SPI，因此可以和 SPI
命令任意交错，不需要额外切换命令。

* 速率：软件 I²C，约 50 kHz @ 24 MHz（3.3V/12 MHz 构建约 25 kHz）。
* 地址：`1010 A2 A1 A0`，`dev7` 的低 3 位直接驱动三个地址脚。
* 写页：设备按 `page` 自动分页，每页写完后用 ACK 轮询等待 24Cxx 的
  内部写周期（最长约 10 ms），不会跨页。

#### `CMD_I2C_PROBE` (0x50)

扫描 `0x50`–`0x57`，回包 2 字节：

```
[0] status
[1] bitmap，bit0..bit7 对应 0x50..0x57（1 = 有 ACK）
```

#### `CMD_I2C_CFG` (0x51)

```
payload : [dev7][addr_bytes][page][blk_bits]
回包    : 1 字节 status
```

* `dev7`：`0x50`–`0x57`，低 3 位驱动 A2/A1/A0 引脚。
* `addr_bytes`：`1`（24C01–24C16）或 `2`（24C32 及以上）。
* `page`：`8 / 16 / 32 / 64 / 128`，用于写入分页。
* `blk_bits`：`0..3`，**仅 `addr_bytes=1` 时有效**。24C04/08/16 的字地址
  只有 8 位，高位地址放在器件地址字节的低位（分别 1/2/3 位），固件会
  按 `addr >> 8` 自动填进去；读操作也会在这些 256 字节块边界重新发起
  传输。24C01/02 传 `0`。
* 省略第 4 字节时按 `blk_bits=0` 处理（旧主机兼容）。
* 默认值：`dev7=0x50, addr_bytes=2, page=32`（24C32/64）。

#### `CMD_I2C_READ` (0x52)

```
payload : [addr32][len32]        小端
回包    : len 字节数据 + 1 字节 status
```

内部用「START + 器件地址(W) + 字地址 + 重复 START + 器件地址(R)」的随机
读时序，顺序读到结尾（I²C 读可以跨页）。

#### `CMD_I2C_WRITE` (0x53)

```
payload : [addr32][len32] + 数据帧（每帧 ≤64 字节，和流式命令一样）
回包    : 4 字节，[status][done24]
```

`done` 是已写入的字节数。主机发完命令后按 64 字节一帧推数据，然后用
4 字节回包收尾。

---

## 5. SPI 时序与限制

* 硬件只支持 **mode 0** 和 **mode 3**（CPOL 可选，CPHA 固定为第一个边沿
  采样）。CH552 主机固定上升沿采样。
* 位序固定 **MSB first**。
* 时钟：`SCK = Fsys / div`，`div ≥ 2`。Fsys = 24 MHz 时最高 12 MHz。
* 每个字节之间有约 1~2 个 Fsys 周期的间隔（CPU 循环开销），不影响
  Flash 的时序要求（tCLH/tCLK 远小于此）。
* 片选由软件控制，`CMD_CS` 与流式命令都可以操作，注意成对使用。
* 分频关系 `SCK = Fsys / SPI0_CK_SE` 来自 WCH 例程的注释
  （`SPI0_CK_SE = 2` 在 16 MHz 例程中标注为 8 MHz），首次上板建议用示波器
  确认实际 SCK 频率，以它为准设置 `div`。

> NAND 的使能/就绪（R/B#）脚本固件没有占用。NAND 建议用
> `0x0F`/`0xC0` 读状态位的方式等待 OIP 清零（见 6.2），这样不需要
> 额外 GPIO。

---

## 6. 典型流程

> **约定**：下文用 `-> n` 标注该命令的**回包长度**，主机必须把 n 字节读走。
> 没有标注的命令无回包。读回包之前不要发下一条命令，否则回包流会错位。

### 6.1 读 JEDEC ID

```
CMD_SET_SPI_CFG [04 00]                  -> 1     # 6 MHz，mode 0
CMD_CS [00]                                       # 拉低 CS（无回包）
CMD_SPI_XFER [9F FF FF FF FF]            -> 6     # status + 5 字节 MISO
CMD_CS [01]
```

回包 `r[0]` 是 status，`r[1..]` 是 MISO。发送 `9F` 的那个字节期间
MISO 还是高阻（`r[1]` 无效），所以：

| 字节 | 含义 |
|---|---|
| `r[2]` | 厂商 ID |
| `r[3]` | 型号/类型 |
| `r[4]` | 容量（log2 字节数） |
| `r[5]` | 扩展字节（厂商自定义） |

`host/nor_id.py` 就是这么解析的：`jdec = rx[1:]`（`rx` 已去掉 status）。

### 6.2 SPI NAND 页读（2 KB 页）

```
# 1) PAGE READ (13h) + 24 位页地址，设备自动 CS
CMD_STREAM_WRITE count=0 pre=[13, A2, A1, A0]      -> 1

# 2) 轮询 GET FEATURE (0Fh C0h) 直到 OIP(bit0) == 0
loop:
  CMD_CS [00]
  CMD_SPI_XFER [0F C0 00]                          -> 4    # status + 3 字节
  CMD_CS [01]
  until (r[3] & 0x01) == 0        # r[1] 是发 0F 时的无效字节，
                                  # r[2] 是地址字节，r[3] 才是 feature

# 3) READ FROM CACHE (03h) + 2 字节列地址 + 1 dummy，读出 2048+64 字节
CMD_STREAM_READ count=2112 pre=[03, 00, 00, 00]    -> 2112 + 1
```

* `CMD_STREAM_READ` 的数据先到，最后一字节是状态。
* 前缀字节数由目标 NAND 决定：`03` 需要 2 字节列地址，部分型号还要
  1 个 dummy 字节（用 `0B` 时则一定是 1 个 dummy）。

### 6.3 SPI NOR 页编程（256 B）

最省往返的写法（设备自动管理 CS）：

```
CMD_STREAM_WRITE count=0   pre=[06]                 -> 1   # WREN
CMD_STREAM_WRITE count=256 pre=[02, A2, A1, A0]     -> 1   # 随后发 4 个数据帧
CMD_STREAM_WRITE count=0   pre=[05, 00]             -> 1   # 占位读状态
```

> `CMD_STREAM_WRITE` 的 `count` 是**数据阶段**字节数，前缀不算在内。
> 页编程命令本身（`02` + 地址）作为前缀发送，因此 256 字节数据正好是
> 4 个 USB 帧。

需要读取状态寄存器时：

```
CMD_CS [00]
CMD_SPI_XFER [05 00]                                -> 3   # status + 2 字节
CMD_CS [01]
# r[1] 是发 05 期间的无效字节，r[2] 才是状态寄存器
# r[2] & 0x01 为 1 表示 WIP（内部忙）
```

也可以把 WREN 和页编程拆成独立片选周期（更接近数据手册时序）：

```
CMD_CS [00]; CMD_SPI_XFER [06 00] -> 3; CMD_CS [01]
CMD_CS [00]
CMD_STREAM_WRITE count=256 pre=[02, A2, A1, A0]     -> 1   # CS 保持低
CMD_CS [01]
```

### 6.4 扇区擦除

```
CMD_STREAM_WRITE count=0 pre=[06]                   -> 1   # WREN
CMD_STREAM_WRITE count=0 pre=[20, A2, A1, A0]       -> 1   # 4 KB 扇区擦除
# 之后轮询状态寄存器 bit0（见 6.3）
```

### 6.5 提速建议

1. 先用低速（`div = 8` 或 `16`）识别 Flash，再 `CMD_SET_SPI_CFG(2, 0)`
   提到 12 MHz。
2. 大块数据始终用 `CMD_STREAM_*`，不要用 `CMD_SPI_WRITE` 逐 62 字节发。
3. 页编程/擦除的 WIP 轮询尽量合并：一次 `CMD_SPI_XFER [05 00]` 只花一个
   往返，不要每条都单独发 `CMD_CS`。
4. 读操作用 `CMD_STREAM_READ`：设备内部用 `0xFF` 产生时钟，主机不需要
   准备 dummy 数据，也不占用 OUT 带宽。

## 7. 时序/性能参考

| 项目 | 值 |
|---|---|
| USB 帧 | 1 ms，64 字节 bulk 帧 |
| 命令往返（OUT+IN） | ≤ 2 帧 |
| SPI 字节 | 移位 16 个 Fsys 周期（12 MHz SCK 下 0.67 µs/B），端到端约 1.3 µs/B |
| 页编程 256 B | 1 命令帧 + 4 数据帧 + 1 状态帧 |
| 理论 SPI 移位吞吐 | ~1.5 MB/s |
| 实测吞吐 | NOR 读 ~660 / 写 ~295 KiB/s；NAND 读 ~626 / 写 ~493 KiB/s |
| 实测瓶颈 | 读已贴近 USB IN 上限；写受 Flash tPP + USB OUT 共同限制 |

---

## 8. 错误处理

* 每条有回包的命令都必须读回包，否则命令流会错位。
* 出现 `ST_LEN` / `ST_PARAM` / `ST_UNKNOWN` 时，说明主机侧组帧有误；
  设备已经丢弃该帧，可以直接发下一条命令。
* `ST_TIMEOUT` 只可能出现在流式命令中（主机在传输中途停止）。设备会
  释放 CS 并回到空闲状态，主机重新发起即可。
* 如果设备运行异常，硬件复位即可（升级固件需要按住 BOOT 重新上电）。

---

## 9. 与参考实现的差异

本协议不是某个现成标准的实现，而是针对「烧录」场景做的精简设计：

* 相比 FTDI MPSSE：不需要主机侧解算 bit 级时序，SPI 完全由硬件产生，
  吞吐更高、代码更简单。
* 相比 flashrom 的 `ft2232_spi` / `ch341a_spi`：命令更贴近 Flash 操作
  （前缀 + 流式数据），一个页操作只需 1 个命令而不是 1 条命令 + N 次
  小传输。
* 相比 CDC-ACM 虚拟串口：没有串口参数协商和字符转义，纯 bulk 传输，
  Linux/Windows 行为一致。

---

## 10. 版本与兼容性

协议版本固定为 **1.0**。新增功能不升协议号，而是：

* 在 `CMD_GET_CAPS` 里加一个能力位（如 `0x0040` NOR 加速、`0x0200`
  `CMD_I2C_*`），主机按位判断是否可用；
* 未知命令返回 `ST_UNKNOWN`，老固件不会因为收到新命令而挂死。

固件本身的变更历史以 git 提交为准（`git log --oneline`），协议文档不再
逐版本记录，避免两处版本号不同步。
