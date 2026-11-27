# 硬件说明

## 1. 最小系统

CH552 内部有 5V→3.3V LDO 和 24 MHz 振荡器，USB 全速收发器也是内置的，
所以最小系统只需要：

```
USB VBUS ──┐
           ├── VCC (5V)
USB D-  ───┤ P3.7 (UDM)
USB D+  ───┤ P3.6 (UDP)
           │
GND ───────┴── GND
```

* `V33` 脚：内部 LDO 的输出，需要外接 0.1 µF + 1 µF 到地；如果外部已有
  3.3 V，可以把 3.3 V 接到 V33 并在 `GLOBAL_CFG` 里关闭 LDO（本固件没做，
  默认使用内部 LDO）。
* USB 时钟来自内部 24 MHz 振荡器经 PLL 得到的 48 MHz。WCH 出厂已做校准，
  bootloader 本身也是用同一时钟枚举的，所以不需要外部晶振；如果个别批次
  出现枚举不稳，可以改用外部 24 MHz 晶振（`CLOCK_CFG` 的 `bOSC_EN_XT`，
  见 `docs/hardware.md` 末尾）。
* `RST` 脚建议接 10 kΩ 上拉到 VCC，并留一个对地按键用于强制进 ISP。
* USB 线上建议串 22 Ω 电阻，D+ 上拉由芯片内部完成。

> CH552 内部 LDO 的输出电流有限（数据手册建议 ≤ 30 mA 量级）。烧录
> SPI NOR/NAND 时目标芯片的峰值电流一般不大，但如果目标是多颗并联或者
> 需要 1.8 V，请用外部电源方案。

### 1.1 主频与供电电压的对应关系（重要）

CH552 数据手册表 8.2.2 对主频有供电电压限制：

| Fsys | VCC（VCC 脚）要求 | 说明 |
|---|---|---|
| 24 MHz | **> 4.4 V** | USB 5 V 供电时可用，本固件默认 |
| 16 MHz | > 3.3 V | 3.3 V 供电时属于临界，不建议 |
| 12 MHz | 无限制 | **3.3 V 供电时必须选这个** |
| 6 MHz | 无限制 | 最低可用主频，USB 全速的下限 |

也就是说：**如果整板由 3.3 V 供电，默认的 24 MHz 是超规格的**。这时请重新
编译：

```bash
make FREQ_SYS=12000000
```

主频变化后 `SCK = Fsys / div`，同样的 `div` 得到一半的 SPI 时钟；上位机
可以照常用 `CMD_SET_SPI_CFG`，只是绝对频率跟着变。

> 32 MHz（`MASK_SYS_CK_SEL = 111`）在 CH552 上被标记为
> **"Reserved, disabled"**：手册 V1.1（2017-09）把最高主频从 32 MHz 降到了
> 24 MHz。实测 32 MHz 时 USB 不能枚举，端到端吞吐也没有帮助（瓶颈在
> USB 全速 bulk），因此固件默认禁止，只保留
> `make FREQ_SYS=32000000 ALLOW_OVERCLOCK=1` 作为时钟/功耗实验，
> **不要用于正常烧录**。

## 2. 引脚配置

### 2.1 哪些引脚能改，哪些不能

**不能改**：SPI0 的时钟和数据脚由芯片内部固定，没有引脚复用选项。

| 引脚 | 功能 |
|---|---|
| P1.7 | SCK |
| P1.6 | MISO |
| P1.5 | MOSI |

**能改**：片选和辅助 GPIO 都是普通 GPIO，全部集中在
`firmware/include/board.h` 一个文件里：

```c
/* 片选：P1.4（SPI0 的 SCS 脚，主模式下是普通 GPIO）。
 * 可以改成任意空闲的 P1.0 ~ P1.4。 */
#define BOARD_CS_BIT 4

/* 辅助 GPIO：端口 + 位 + 驱动方式，最多 4 个槽位。
 * 端口可以是 1 或 3（即 P1.x / P3.x），0xFF 表示槽位未使用。 */
#define BOARD_GPIO0_PORT 3          /* P3.2 -> /WP              */
#define BOARD_GPIO0_BIT  2
#define BOARD_GPIO0_MODE BOARD_GPIO_PP

#define BOARD_GPIO1_PORT 3          /* P3.4 -> /HOLD            */
#define BOARD_GPIO1_BIT  4
#define BOARD_GPIO1_MODE BOARD_GPIO_PP

#define BOARD_GPIO2_PORT 0xFF       /* 未使用                    */
#define BOARD_GPIO3_PORT 0xFF       /* 未使用                    */
```

驱动方式三选一：

| `BOARD_GPIO*_MODE` | 含义 | 适用场景 |
|---|---|---|
| `BOARD_GPIO_PP` | 推挽输出，两电平都主动驱动（默认） | `/WP`、`/HOLD`：板上没有上拉也能工作 |
| `BOARD_GPIO_OD` | 开漏，释放时为高阻 | 目标板已有上拉，不想硬驱动 |
| `BOARD_GPIO_IN` | 高阻输入 | 只读，比如接 NAND 的 R/B# |

改完之后重新 `make` 即可，其它代码（SPI 初始化、方向配置、CS 时序、
`CMD_GPIO_*` 命令）会自动跟着变。板上还有 `board.c` 负责上电时把这些
引脚置成空闲状态。

`P1.4` 在主模式下不会被 SPI 外设占用，所以既能当片选，也能当普通 GPIO；
WCH 官方例程也是这么做的。

### 2.2 片选（CS）

* 低有效，`BOARD_CS_ACTIVE` 的极性直接体现在 `CS_ASSERT()` /
  `CS_DEASSERT()` 两个宏里，需要高有效时改这两行。
* 由软件驱动，因此一条命令可以在多个 SPI 阶段之间保持低电平。
* 上电、USB 复位、`CMD_SET_SPI_CFG` 都会把它释放。

### 2.3 辅助 GPIO

默认映射（对应常见 CH552 编程器板）：

| 索引 | 引脚 | 接 Flash | 默认电平 |
|---|---|---|---|
| 0 | P3.2 | `/WP` | **高**（可写） |
| 1 | P3.4 | `/HOLD` | **高**（芯片正常响应） |
| 2/3 | — | 未使用 | — |

* 上电时 `board_init()` 会把它们都驱到**高电平**，所以即使板上没有上拉
  电阻，Flash 也是可写、可响应的状态。
* `CMD_GPIO_WRITE pin=0 value=0` 拉低 `/WP` → 写保护；`value=1` 恢复可写。
* `CMD_GPIO_WRITE pin=1 value=0` 拉低 `/HOLD` → 芯片停止响应（可以用来
  验证接线，或让共享总线的另一颗片子彻底让出）。
* 驱动方式由 `board.h` 的 `BOARD_GPIO*_MODE` 决定（推挽 / 开漏 / 输入），
  换板子只改这一个文件，上位机命令不用变。

方向配置（`spi_init()` 里完成）：

```c
P1_MOD_OC &= ~(bSCK | bMISO | bMOSI | bSCS);  // 全部推挽
P1_DIR_PU |=  (bSCK | bMOSI | bSCS);          // 输出
P1_DIR_PU &= ~bMISO;                           // 输入，无上拉
```

MISO 不要加上拉：Flash 在未被选中时会把 SO 置为高阻，上拉会掩盖总线
冲突，也不利于判断芯片是否在位。

## 3. 可选控制脚

| 引脚 | 用途 | 控制方式 |
|---|---|---|
| P3.2 | `/WP`（推挽，默认高 = 可写） | `CMD_GPIO_WRITE`，pin = 0，value 0 = 写保护 |
| P3.4 | `/HOLD`（推挽，默认高 = 正常） | `CMD_GPIO_WRITE`，pin = 1，value 0 = 保持 |
| P1.0 ~ P1.3 | 未使用 | 可自行在 `board.h` 里改成辅助 GPIO |
| P3.0/P3.1 | UART0 调试口（仅 `DE_PRINTF=1` 时编译） | 115200 8N1 |

`/WP` 和 `/HOLD` 由固件主动驱动，因此**不需要外部上拉电阻**（目标板上
原有的上拉也不会冲突，因为固件输出高电平）。如果目标板上有其它驱动器
接在同一根线上，把对应槽位改成 `BOARD_GPIO_OD` 更安全。

> 如果要接 NAND 的 R/B#：最简单的做法是用 `0F C0` 读 feature 寄存器判断
> OIP，不需要额外接线。确实需要硬件握手时，把某个槽位改成
> `BOARD_GPIO_IN` 并接到 R/B# 即可，`CMD_GPIO_READ` 可以读回电平。

## 4. 接线示例（SPI NOR，SOIC-8）

标准 25 系列 SPI NOR 的 8 脚封装：

| 脚 | 名称 | 说明 |
|---|---|---|
| 1 | /CS | 片选 |
| 2 | DO (IO1) | 数据输出 |
| 3 | **/WP (IO2)** | 写保护，低有效 |
| 4 | GND | 地 |
| 5 | DI (IO0) | 数据输入 |
| 6 | CLK | 时钟 |
| 7 | **/HOLD (IO3)** | 保持，低有效 |
| 8 | VCC | 电源 |

```
CH552            W25Qxx / GD25Qxx (SOIC-8)
P1.7  SCK    ─── 6  CLK
P1.6  MISO   ─── 2  DO (IO1)
P1.5  MOSI   ─── 5  DI (IO0)
P1.4  CS#    ─── 1  CS#
P3.2  /WP    ─── 3  /WP   (IO2)
P3.4  /HOLD  ─── 7  /HOLD (IO3)
3V3          ─── 8  VCC
GND          ─── 4  GND
```

`/WP` 和 `/HOLD` 都接到 MCU，由固件**主动驱动为高**（推挽输出），所以：

* **不需要外部上拉电阻**；目标板上原有的 10 kΩ 上拉也完全兼容。
* `/WP` 为低时芯片忽略所有 program/erase 命令（读和读 ID 不受影响）。
* `/HOLD` 为低时芯片连时钟都不响应，读 ID 会返回全 `FF` —— 这是最容易
  误判成"没接芯片"的故障。固件上电即把它拉高，从根上避免这个坑。

> 少数型号（例如 W25Q32FW 的 IM 订购选项）把 pin 3 复用为 `/RESET`
> 而不是 `/WP`，接线相同，固件把它当普通高电平即可。

### 4.1 写保护与保持控制

两条命令即可切换：

| 操作 | 效果 |
|---|---|
| `CMD_GPIO_WRITE pin=0 value=0` | 拉低 `/WP` → 写保护 |
| `CMD_GPIO_WRITE pin=0 value=1` | 拉高 `/WP` → 可写（默认） |
| `CMD_GPIO_WRITE pin=1 value=0` | 拉低 `/HOLD` → 芯片停止响应 |
| `CMD_GPIO_WRITE pin=1 value=1` | 拉高 `/HOLD` → 正常（默认） |
| `CMD_GPIO_READ pin=0 / 1` | 回读当前电平 |

典型用法：

* **验证写保护**：把 `pin=0` 拉低后再发页编程，命令会被芯片忽略，用来
  确认 SRP 保护逻辑或测试时序。
* **共享总线**：把 `pin=1` 拉低可以让同一总线上的另一颗芯片彻底让出
  （比只拉高 CS 更彻底）。
* **恢复被锁的片子**：有些板子把 `/WP` 硬件接死在低电平，表现为"能认
  ID、写不进去"。用 `CMD_GPIO_READ pin=0` 读回 0 即可确认。

如果目标板上已有其它驱动器接在这两根线上，把 `board.h` 里对应的
`BOARD_GPIO*_MODE` 改成 `BOARD_GPIO_OD`（开漏），避免硬顶。

## 4.2 同一座子插 24Cxx（I²C EEPROM）

24 系列（24C01–24C512）和 25 系列共用同一个 8 脚座子，脚位刚好能对上，
**不需要改板**：

| 座子脚 | 25 系列 | 24 系列 | CH552 | 备注 |
|---|---|---|---|---|
| 1 | /CS | A0 | P1.4 | 固件驱动到固定电平 |
| 2 | DO | A1 | P1.6 | 同上 |
| 3 | /WP | A2 | P3.2 | 同上 |
| 4 | GND | GND | — | |
| 5 | DI | **SDA** | P1.5 | 开漏 + 内部上拉 |
| 6 | CLK | **SCL** | P1.7 | 开漏 + 内部上拉 |
| 7 | /HOLD | **WP** | P3.4 | 写操作时拉低 |
| 8 | VCC | VCC | — | |

* 板上**没有外部上拉电阻**，靠 CH552 的准双向模式（`Pn_MOD_OC=1` +
  `Pn_DIR_PU=1`，即开漏带内部上拉）。速度约 50 kHz（24 MHz 主频），
  台面短线足够；如果 ACK 不稳定，只能加 4.7 kΩ 外部上拉。
* SDA/SCL 借用 SPI 引脚，`CMD_I2C_*` 执行前会把 `SPI0_CTRL` 清零把引脚
  还给 GPIO，执行完再由 `spi_init()` 恢复，SPI 命令不受影响。
* 24C04/08/16 的字地址只有 8 位，高位地址在器件地址字节里（1/2/3 位），
  固件按 `addr >> 8` 自动填；24C32 及以上用 2 字节字地址。
* 每个写页（page，24C02 是 8 B、24C256 是 64 B）有一次约 5 ms 的内部
  写周期，整片写入按分钟计。

## 4.3 串口模式（默认编入，`make CDC=0` 可排除）

固件默认带一个 USB 串口"人格"，由 **P3.3** 在启动时选择：

| P3.3 | 枚举结果 | 用途 |
|---|---|---|
| 高 / 悬空（内部上拉） | `1a86:5507` | USB-SPI 桥（原有功能） |
| 低（接 GND） | `1a86:5508` | USB CDC 串口 |

串口引脚是 **P1.6 = RXD1（输入）**、**P1.7 = TXD1（输出）**，也就是座子
的 2 脚和 6 脚，和 SPI 的 MISO/SCK 复用——两种人格不会同时运行，所以不冲突。
`PIN_FUNC.bUART1_PIN_X` 保持复位值 0，正好是这个映射。

* 默认波特率 115200，主机 `SET_LINE_CODING` 可以改（24 MHz 下 115200 误差
  0.16%；12 MHz 构建建议用 57600）。
* PID 与桥分开，Windows 才会给串口自动装 `usbser.sys`，同时不影响桥的
  WinUSB 绑定。**不要改成同一个 PID。**
* 启动时对 P3.3 采样 **3 次、间隔 1 ms**，按多数电平决定模式，避免上电
  瞬间的抖动或插拔动作选错；电平判定后固定到下次复位。
* 建议 P3.3 加一个 10 kΩ 外部上拉，避免悬空时被干扰误进串口模式。
* Windows 10/11 免驱；Windows 7 需要装一个 CDC 的 `.inf`。

## 5. 接线示例（SPI NAND，WSON8）

```
CH552            SPI NAND (WSON8)
P1.7  SCK    ─── CLK
P1.6  MISO   ─── DO (IO1)
P1.5  MOSI   ─── DI (IO0)
P1.4  CS#    ─── CS#
P3.2  /WP    ─── /WP   (IO2)
P3.4  /HOLD  ─── /HOLD (IO3)
3V3          ─── VCC
GND          ─── GND
```

规则和 NOR 完全一样。NAND 的 `R/B#` 只有在 TSOP48 之类的大封装上才有，
WSON8 没有这个脚；等待内部操作完成用 `GET FEATURE (0F C0)` 轮询 OIP
即可，不需要额外接线。

> 老型号如果没有 OIP 位，可以读 `0F C0` 状态字节的 bit0，或者换用带
> R/B# 的封装并把该脚接到 P3.2 或 P1.0–P1.3（见第 3 节）。
> P3.3 是串口模式选择脚，别占用（除非用 `make CDC=0` 排除了 CDC）。

## 6. 供电与信号完整性

* SCK 最高 12 MHz（Fsys/2）。杜邦线连接时建议降到 3–6 MHz
  （`CMD_SET_SPI_CFG(4, 0)` 或 `(8, 0)`，24 MHz 下分别是 6 / 3 MHz），
  否则容易受反射影响。
* PCB 上建议 SCK/MOSI 串 22–33 Ω，MISO 直连。
* Flash 的 VCC 就近放 0.1 µF + 1 µF 去耦。
* 如果目标板自己给 Flash 供电，务必**断开 CH552 的 3V3 到目标 VCC**，
  只共地，否则两边 LDO 会打架。
* 在板烧录且目标板不加电时，`/WP`、`/HOLD` 被 MCU 推挽驱动为高，会经
  Flash 的 ESD 保护二极管给目标板"漏电"。目标板功耗很小的话，建议在这
  两根线上各串 100~330 Ω，或者把 `board.h` 里对应槽位改成
  `BOARD_GPIO_OD` 并依赖目标板自带的上拉。

## 7. 固件升级

按住 BOOT 键（或短接 P3.6 到 3.3 V 的特定组合）后上电，芯片直接进入
WCH bootloader（VID:PID = `4348:55E0`），然后用 WCHISPTool / ch55xtool
烧录。

> 1.2 及更早的固件实现过 `CMD_BOOTLOADER` 软件跳转，但实测不可靠：
> 跳转后不枚举，而且出现过**没有发送该命令却自行跳到烧录模式**的情况。
> 1.3 已把这条命令和跳转代码整体移除，升级只能按 BOOT。

注意：CH552 的 bootloader 位于 `0x3800–0x3FFF`（2 KB），用户程序区为
`0x0000–0x37FF`（14 KB）。默认构建（含 CDC）约 11.6 KB，`make CDC=0` 约 10.4 KB。

## 8. 电流/功耗参考

| 状态 | 电流（典型） |
|---|---|
| 运行，USB 已枚举，SPI 空闲 | ~12 mA |
| 运行，SPI 12 MHz 连续传输 | ~15 mA |
| USB 挂起（本固件不主动休眠） | ~10 mA |

本固件为了「随时可恢复、不打断正在编程的 Flash」，没有实现 USB 挂起
休眠。如果需要低功耗，可以在 `usb.c` 的 `UIF_SUSPEND` 分支里加入
`PCON |= PD` 和唤醒配置。

## 9. 使用外部晶振

如果内部振荡器的 USB 时钟裕量不足（极少见），可以改用 24 MHz 晶振：

```c
SAFE_MOD = 0x55;
SAFE_MOD = 0xAA;
CLOCK_CFG |= bOSC_EN_XT;    /* 使能外部振荡器 */
CLOCK_CFG &= ~bOSC_EN_INT;  /* 关闭内部振荡器 */
SAFE_MOD = 0x00;
```

改完后 Fsys 仍然是 24 MHz（`SYS_CK_24M`），SPI 分频关系不变，固件其余
部分不需要修改。晶振负载电容按晶振规格选取（通常 2 × 12–22 pF）。
