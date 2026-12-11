# CPU 与系统部件导航

本项目包含不同的 CPU 实验；同在一个仓库不表示运行时连接到同一颗 CPU。

| 目录 | 作用 | 从哪里开始 |
|---|---|---|
| `cpu16/` | 16 位、单内部总线、非流水的多周期教学 CPU | [Core](cpu16/core.hpp)、[总线](cpu16/bus.hpp)、[数据通路](cpu16/datapath.hpp) |
| `rv32/` | 32 位 RISC-V CPU；支持多周期和五级流水线 | [RV32Core](rv32/core.hpp)、[多周期数据通路](rv32/datapath/rv32.hpp)、[流水线](rv32/pipeline/pipeline.hpp) |
| `shared/` | 两套实验目前复用或交织的控制、译码、MMU 和教学代码 | [控制器](shared/control_unit/control_unit.hpp)、[译码器](shared/decoder/decoder.hpp)、[MMU](shared/mmu/README.md) |
| `cache/`、`controller/` | 系统 Cache 和控制器部件 | [Cache](cache/README.md)、[内存控制器](controller/memory/README.md) |

`shared/` 表示目前的代码复用边界，不表示每个文件都能独立于两套 CPU 使用：例如共同控制器同时包含 16 位及 RV32 的控制路径。类和命名空间仍保留原有名称；代码的运行行为没有因目录迁移改变。

仓库根目录 `main.cpp` 演示 16 位 `Core`。它使用内部程序数组模拟取指，尚未连接 Cache、DIMM 和外设。`SoC` 使用 RV32，默认选择流水线并连接数据 Cache 与系统互连；其指令取自独立 ROM。SystemC 平台使用 RV32 多周期模式，通过独立指令/数据 Cache 连接共享内存。不同入口的配置不能互相推断。

根目录 `dimm/` 和 `devices/` 是系统内存及设备模型，`rtl/` 是独立 RTL 实验，`tests/` 是验证程序；它们不因目录独立就自动接入 16 位 CPU。两套 C++ CPU 的具体数据通路见[对照说明](CPU_DATAPATH.md)。

## RV32 原子指令和双 hart

`SoCConfig::hart_count = 2` 让同一份指令 ROM 在两个 hart 上启动。`SoC::cpu(i)` 和 `SoC::data_cache(i)` 可查看各 hart 的状态，客户程序通过 `mhartid` 区分 hart。两者共享 RAM，各自拥有写穿数据 Cache。设备外部中断仍投递给 hart 0。SystemC 平台提供单 hart 的 LR/SC 执行路径。

`lr.w` 在 RAM 数据拍内读出一个对齐的 32 位字，并为当前 hart 建立一个 32 B 的物理地址保留。`sc.w` 在一次数据拍内完成检查、消费保留和条件写入。成功时把 `rs2` 的值写入 RAM 并把 `rd` 置零。失败时 `rd` 收到 `1`，RAM 无写入。CPU、DMA 和宿主通过内存控制器提交的写入都会作废重叠保留，并更新 Cache 中已有的副本。异常、中断进入以及 `mret` / `sret` 清除本 hart 的保留。定时 RAM 端口须能在一个数据拍内传输完整的字，MMIO 访问触发访问异常。[保留集](controller/reservation/reservation_set.hpp) · [共享内存控制器](controller/memory/memory.hpp)

两种指令接收 `aq` / `rl` 编码。模型按序完成每个 hart 的数据事务，写穿存储在确认后才退休，因此也为普通访存提供这一顺序。下面的自旋锁将 `a0` 指向初始值为零的 RAM 锁字。

```asm
    li      t2, 1
retry:
    lr.w.aq t0, (a0)
    bnez    t0, retry
    sc.w    t1, t2, (a0)
    bnez    t1, retry
    # 临界区
    fence   rw, w
    sw      zero, (a0)
```

运行 `bash tests/run_pipeline.sh` 可验证双 hart 并发递增、竞争失败重试、DMA 作废保留以及异常处理。实现范围为 C++ 教学模型的 `Zalrsc` 指令，`misa.A` 保持为 0。

## SystemC 多时钟域

根目录 `main.cpp` 的 16 位演示、独立 `RV32Core` 测试和 C++ `SoC` 仍按单系统节拍运行，
`SoC::tick()` 的调用顺序未变。正式 SystemC `Platform` 在 `--clock-mode multi` 下为 CPU、Fabric、
DRAM、PCIe、NVMe、HDD、NIC 和板级时基建立独立时钟域；CPU⇄Fabric 经 `DomainDmaBus`，
RAM 数据拍经 `MemoryDomain`，BAR/设备 DMA 经 `MmioDomain`/`DomainDmaBus` 的 `PcieLink`
在 PCIe 边沿分段转发，设备/CPU IRQ 经 `LevelSync` 两级同步，RAM→Cache 写监听经 CPU 域两沿队列。
默认不带该开关时仍是原有单时钟行为。详见 `docs/SYSTEMC_PLATFORM.md` 和 `docs/TIMING_CONTRACT.md`。
