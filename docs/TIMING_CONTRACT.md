# 时序合同与参考配置

本文件记录项目当前可验证的时序，不把 C++/SystemC 的组合函数等同于门级延迟。
指令语义采用 RV32IM 与项目文档中的特权子集；没有经过 RISC-V 架构兼容认证。

## 参考配置

系统级主线选 `simulation/systemc/platform.hpp`：单 hart、硬布线多周期 RV32Core，
共享 DIMM，经 I/D Cache、TLM 总线和 MMU 取指/访存；平台的默认 50 μs 周期是教学缩放，
不是目标芯片频率。微程序、多周期本地 ROM/RAM 及旧流水线继续作为独立对照配置。
SystemC 每个有效时钟依次推进总线、部件、IRQ、CPU 和观测相；delta 周期不计额外 CPU 拍。

一拍表示一次 `RV32Core::tick()` 或平台有效 CPU 相。状态在边沿更新；组合译码、寄存器读、
普通 ALU、PMP 检查可在拍内完成。暂停、复位、等待总线与 fault 的实际语义分别见
`docs/SYSTEMC_PLATFORM.md` 和 `docs/control-unit.md`。不能由 C++ 对象大小推导控制字宽。

## 多时钟域平台

SystemC `Platform` 默认仍是单时钟（50 µs/拍），现有基线与 C++ `SoC` 不变。
`--clock-mode multi` 显式启用独立域：CPU 2 µs、Fabric 5 µs、内存 8 µs、PCIe 10 µs、
NVMe 13 µs、HDD 50 µs、NIC 17 µs、板级时基 50 µs。参考配置为 100 kHz（10 µs），
各域按整数倍/分频得到上述周期，也可用 `--clock-period`/`--clock-phase` 覆盖；
`--clock-period` 的显式零值被拒绝，零只作为内部默认哨兵。

多域下 `step()` 推进一个 CPU 拍，`run(N)` 推进 N 个 CPU 拍，并执行到该 CPU 边沿为止
其他域的事件。批量 `run(N)` 与 N 次 `step()` 停在同一模拟时间。截止时刻是最后一个 CPU 边沿
加上边界探针，探针取 `1 ps` 与 SystemC 时间分辨率中的较大值。`run(N)` 在设置预算前校验这个
截止时刻是否同时落在 `uint64` 皮秒时间线和 SystemC 原生时间范围内。超范围时在推进前抛出
`overflow_error`，模拟时间和 CPU 拍数保持调用前的值。运行期间异常退出时清除剩余预算。
各域时钟保留范围内的翻转，并取消越出时间上限的后续翻转。`power_on()` 和 `reset()` 在修改状态前
用同一时间上限校验复位保持区间。外部 SystemC 进程调用 `sc_pause()` 时，只推进 delta cycle 也算
进展，多域运行和复位保持都会继续到原定截止时刻。
跨域消息在发送后的第二个接收域有效边沿可见。同刻边沿和暂停期间的边沿都不计入同步延迟。
同刻边沿先全部登记，再执行各域回调。
绝对时间跨域队列在所需接收边沿不可表示时抛出 `overflow_error`，原有队列内容保持完整。
确实发生在最后一个可表示时刻的边沿仍可完成消息同步。
CPU⇄Fabric 使用 `DomainDmaBus` 的有界队列，CPU⇄Fabric⇄DRAM 的 RAM 数据拍使用
`MemoryDomain`，LR/SC 检查与条件写在同一 DRAM 边沿完成。CPU→Fabric 和 Fabric→DRAM 两段只合并
同一 master 在同一接收域有效边沿生效的清除。Fabric 先向下游端口提交可见数据请求，再转发清除。
DRAM 先应用已可见的清除，再执行本边沿的数据拍。PCIe/设备 BAR 与设备 DMA 使用
`MmioDomain`/`DomainDmaBus` 的 `PcieLink` 在 PCIe 边沿分段转发，队列满时先确认容量再移动消息；
设备/CPU IRQ 使用 `LevelSync` 两级同步；RAM→Cache 写监听经 CPU 域两沿队列并在依赖响应前应用。
写监听队列有界：DRAM 域在提交 RAM 写前预留通知容量，失败则后续内存边沿重试；冷启动装载不入队。
宿主在暂停时直接写 RAM 同样在提交与保留失效前检查时间范围和队列容量。时间超范围时抛出
`overflow_error`，满队列时抛出 `length_error`，两种情况都保留原有 RAM 和保留集。
平台时间换算使用 `sc_time::value()` 的整数刻度，先约分再乘并检查溢出，避免长模拟的浮点皮秒漂移或回绕。
可选 DRAM 的 `tRCD`/`tRP`/`tCAS` 在多域模式下按 **DRAM 域拍**计，单时钟模式仍按系统拍计。
板级时基为 50 µs，CLINT `mtime` 对应 20 kHz。

## 可复现实验基线

下表只适用于独立 Core 的**本地理想指令/数据存储，且没有总线等待或中断**。
周期从开始取指到该指令退休；流水线从空流水线开始。普通算术指令的流水线吞吐量不由单条延迟推断。

| 指令类别 | 硬布线 | 微程序 | 说明 |
|---|---:|---:|---|
| 普通算术、跳转、store | 10 | 通常 11 | 微程序 LUI/AUIPC/JAL、JALR 可走更短序列 |
| load | 15 | 16 | 本地功能存储配固定读等待 |
| 条件分支 | 10 | 12 | 微程序额外条件下址 |
| 普通无符号乘除 | 42 | 43 | 启动 1 拍，32 个迭代拍；含取指和写回 |
| MULHSU 修正 | +0～1 | +0～1 | 无符号乘数最高位为 1 时增加 ALU 修正拍 |
| 有符号除法修正 | +0～2 | +0～2 | 非零商、余数按符号分别经 ALU 修正 |
| 除零/有符号商溢出 | 10 | 11 | 启动拍得到规定结果；不触发算术陷入 |

可实际测量而不依赖手抄数据：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror examples/timing/baseline.cpp -o /tmp/colab-timing
/tmp/colab-timing
```

SystemC 的 Cache、总线拥塞、页表读取、DMA 和设备响应可能延长上述时间，且背压无承诺的
有限上界；不能把理想 Core 数字当成整机最大周期。`step_instruction` 的 cycle limit 是
宿主超时保护，并不是 ISA 或硬件的最大执行周期。

## 一致性和证据

- 乘除单元保存 X、P/R、Q、计数和 busy/done；每轮复用 32 位 ALU，最多一次加或减，
  输出再经组合移位并在该拍末锁存。额外符号修正各占一拍。
- 硬布线与微程序等待 done，流水线保持 EX/ID/IF，同时允许更老指令退休；中断及较老故障
  可冲刷未退休乘除，返回后重试。详细时序和逐拍命令见 [RV32M](rv32-muldiv.md)。
- SystemC 的 Sv32 每次 CPU 访问最多完成一个 PTE 读取；独立教学配置仍可选择同步走表。
  VCD 的 `walk_busy`、`walk_level`、`walk_pte_address` 和 `walk_pending` 显示当前走表状态。
  默认采用 Svade：A/D 未满足时产生页故障，由软件修复；它不是硬件自动置 A/D。
- 可选 [DRAM 命令模型](DRAM_TIMING.md) 实现 PRE/ACT/CAS 和 tRP/tRCD/tCAS；Cache 命中可选
  一拍或两拍。默认保留旧时序，需显式启用逐拍 DRAM。TLM、Bare 教学 MMU、Cache 阵列及 DIMM
  仍不是门级或完整 JEDEC 时序模型。
  项目的阶段性进度以实现和测试为准，不能把目标合同写成已交付功能。

回归入口：`tests/run_control_units.sh`、`tests/run_pipeline.sh`、
SystemC CTest（含 `systemc_platform_muldiv`、`sv32_translation`、多域 `multiclock_clock`/
`memory_domain`/`systemc_platform_multiclock*`/`systemc_machine_multiclock*` 和可选 compiler smoke）。
