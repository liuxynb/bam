# BaM 系统架构中由 GPU 发起的按需高吞吐存储访问（GPU-Initiated On-Demand High-Throughput Storage Access in the BaM System Architecture）

**这是 BaM 系统（ASPLOS '23）的开源实现。非常欢迎对本代码库做出贡献。**

## 摘要（Abstract）

图形处理器（GPU）传统上一直依赖 CPU 来编排对数据存储的访问。这种方法非常适合数据访问模式已知的 GPU 应用，因为这些应用能够将数据集切分，并以流水线方式在 GPU 中进行处理。
然而，许多新兴应用（例如图分析与数据分析、推荐系统或图神经网络）需要对存储进行细粒度、数据依赖型的访问。由于高昂的 CPU-GPU 同步开销、I/O 流量放大以及较长的 CPU 处理延迟，由 CPU 编排存储访问并不适合这类应用。由 GPU 自主编排（self-orchestrated）的存储访问将 CPU 移出了存储控制路径，避免了上述开销，从而有望以高得多的速度支持这些应用。然而，目前仍缺乏能够支持 GPU 高效自主编排存储访问的系统架构与软件栈。

在本工作中，我们提出了一种全新的系统架构 **BaM**，它为 GPU 代码高效访问存储提供了底层机制，并实现了 GPU 自主编排的存储访问。BaM 具有一个细粒度的软件缓存，用于在合并存储数据请求的同时最小化 I/O 放大效应。该软件缓存通过高吞吐队列与存储系统通信，使现代 GPU 中海量并发线程能够以足够高的速率生成 I/O 请求，从而充分利用存储设备和系统互连带宽。实验结果表明，运行在 BaM 上的 GPU 自主编排存储访问在 BFS 和 CC 图分析基准测试中分别实现了 1.0$\times$ 和 1.49$\times$ 的端到端加速，同时将硬件成本降低了高达 21.7$\times$。我们的实验还表明，在相同硬件上运行时，GPU 自主编排存储访问使数据分析工作负载的速度提升了 5.3$\times$。

### DeepWiki BaM 代码文档

我们已对 BaM 代码库进行了索引，以便大家更轻松地理解 BaM 代码库。DeepWiki 链接在此：[https://deepwiki.com/ZaidQureshi/bam](https://deepwiki.com/ZaidQureshi/bam) （尚未核验其正确性）

## 硬件 / 系统要求（Hardware/System Requirements）

本代码库需要特定类型的硬件和特定的系统配置，才能正常运行并发挥高性能。

### 硬件要求

* 支持 PCIe P2P 的 x86 系统
* 一块 NVMe SSD。任意 NVMe SSD 均可。
* 请确保该 SSD 上没有任何需要保留的数据，因为如果应用程序发起请求，系统可能会向该 SSD 写入数据。


* 一块 Volta 或更新架构的 NVIDIA Tesla / 数据中心级 GPU。Tesla V100 / A100 / H100 均满足这两项要求。
* 需要 Tesla 级 GPU 是因为它可以将全部显存暴露出来用于 PCIe P2P 访问。（NVIDIA Tesla T4 无法使用，因为它仅提供 256MB 的 BAR 空间）
* 需要 Volta 或更新架构的 GPU 是因为我们依赖从 Volta 架构起才支持的内存同步原语。


* 支持 PCIe 设备 `Above 4G Decoding`（大于 4G 地址空间解码）的系统。
* 这是对超过 4GB 内存的 PCIe 设备（特别是 GPU 显存）进行寻址所必需的。
* 该功能可能需要在系统的 BIOS 中手动启用（ENABLED）。
* 为了实现高吞吐部署，我们建议使用 PCIe Switch（交换芯片）连接服务器中的 GPU 和 SSD。经过 IOMMU 会导致性能下降。



### 系统配置

* 如上所述，需要在 BIOS 中启用（ENABLED）`Above 4G Decoding`。
* 为了便于调试，应禁用系统的 IOMMU。
* 在 Intel 系统中，这需要在 BIOS 中禁用 `Vt-d`。
* 在 AMD 系统中，这需要在 BIOS 中禁用 `IOMMU`。


* Linux 中的 `iommu` 支持也必须禁用，具体检查和禁用方法请参见[下方说明](https://www.google.com/search?q=%23disable-iommu-in-linux)。
* 如果系统 BIOS 中提供 `ACS` 选项，必须将其禁用。
* 较新的 Linux 内核（即 5.x 版本）。
* CMake 3.10 或更高版本，以及适用于 CMake 的 *FindCUDA* 包。
* GCC 5.4.0 或更高版本。编译器必须支持 C++11 和 POSIX 线程。
* CUDA 12.3 或更高版本。
* NVIDIA 驱动（至少 440.33 或更高版本）。
* 我们测试过的内核版本为 5.8.x。由于内核 API 发生了巨大变化，更新的内核（如 6.x）可能无法与 BaM 兼容。
* NVIDIA 驱动的内核模块符号（Kernel module symbols）及头文件。编译这些符号的说明见[下方](https://www.google.com/search?q=%23compiling-nvidia-driver-kernel-symbols)。
* 在内核版本高于 Ubuntu 20.04 的 Ubuntu 发行版中，P2P 驱动的实现可能已发生变化，从而可能导致不兼容问题。

### 在 Linux 中禁用 IOMMU

如果你正在使用 CUDA 或为自己的自定义设备实现支持，你需要显式禁用 IOMMU，因为目前 Linux 上针对 P2P 的 IOMMU 支持还不够稳定。如果你不依赖 P2P，事实上我们建议保持 IOMMU 开启（*on*），以防止非法写入破坏内存。

要检查 IOMMU 是否已开启，可以执行以下命令：

```
$ cat /proc/cmdline | grep iommu

```

如果 `grep` 找到了 `iommu=on` 或 `intel_iommu=on`，则说明 IOMMU 已启用。

你可以从 `/etc/default/grub` 文件的 `CMDLINE` 变量中移除 `iommu=on` 和 `intel_iommu=on`，然后重新配置 GRUB 来禁用它。下次重启后，IOMMU 将处于禁用状态。

### 编译 NVIDIA 驱动内核符号

通常，NVIDIA 驱动的内核源码安装在 `/usr/src/` 目录下。
例如，如果 NVIDIA 驱动版本为 `470.141.03`，那么源码将位于 `/usr/src/nvidia-470.141.03` 目录中。
假设驱动版本为 `470.141.03`，为了获取内核符号，你需要以 `root` 用户身份执行以下命令：

```
$ cd /usr/src/nvidia-470.141.03/
$ sudo make

```

#### 致 ASPLOS AOE（工件评估）评审：所有上述配置均已在提供的机器上正确设置完毕！

## 构建项目（Building the Project）

在项目根目录下，执行以下操作：

```
$ git submodule update --init --recursive
$ mkdir -p build; cd build
$ cmake ..
$ make libnvm                         # 构建核心库
$ make benchmarks                     # 构建基准测试程序

```

CMake 配置_理应_自动检测 CUDA、NVIDIA 驱动和项目库的位置。CUDA 通过 CMake 的 *FindCUDA* 包定位，而 NVIDIA 驱动的位置可以通过覆盖 CMake 的 `NVIDIA` 定义来手动指定（例如 `cmake .. -DNVIDIA=/usr/src/nvidia-470.141.03/`）。

在此之后，你还应该为 NVMe 设备编译自定义的 `libnvm` 内核模块。
假设当前位于项目根目录，请运行以下命令：

```
$ cd build/module
$ make

```

## 加载 / 卸载内核模块（Loading/Unloading the Kernel Module）

为了能够为 NVMe 设备使用自定义内核模块，我们首先需要将该 NVMe 设备从默认的 Linux NVMe 驱动中解绑（unbind）。
为此，我们需要找到该 NVMe 设备的 PCI ID。
我们可以通过查看内核日志来查找它。例如，如果所需的 NVMe 设备映射到 `/dev/nvme0` 块设备，我们可以执行以下命令来查找 PCI ID：

```
$ dmesg | grep nvme0
[  126.497670] nvme nvme0: pci function 0000:65:00.0
[  126.715023] nvme nvme0: 40/0/0 default/read/poll queues
[  126.720783]  nvme0n1: p1
[  190.369341] EXT4-fs (nvme0n1p1): mounted filesystem with ordered data mode. Opts: (null)


```

第一行给出了 `/dev/nvme0` 设备的 PCI ID 为 `0000:65:00.0`。

要解绑该设备的 NVMe 驱动，需要以 `root` 用户身份执行以下命令：

```
# echo -n "0000:65:00.0" > /sys/bus/pci/devices/0000\:65\:00.0/driver/unbind

```

请对每一个你希望在本系统中使用的 NVMe 设备执行此操作。

现在，我们可以从项目根目录使用以下命令加载自定义内核模块：

```
$ cd build/module
$ sudo make load

```

这应该会为每个未绑定到默认 NVMe 驱动的控制器创建一个 `/dev/libnvm*` 设备文件。

可以使用以下命令从项目根目录卸载该模块：

```
$ cd build/module
$ sudo make unload

```

可以使用以下命令从项目根目录重新加载（先卸载再加载）该模块：

```
$ cd build/module
$ sudo make reload

```

## 运行示例基准测试（Running the Example Benchmark）

类似 fio 的基准测试程序会被编译为 `build` 目录下的 `./bin/nvm-block-bench` 二进制文件。
它的基本工作原理是为每个 GPU 线程分配（随机或顺序的）NVMe 块 ID，然后启动一个 GPU Kernel，由 GPU 线程在其中发起相应的 I/O 请求。
当存在多个可用 NVMe 设备时，线程（以 32 个线程为一组）会以轮询（round-robin）方式自行分配 SSD，从而使请求均匀分布到各个 NVMe 设备上。
由于需要直接访问 `/dev/libnvm*` 文件，该程序必须使用 `sudo` 运行。
程序参数如下：

```
$ ./bin/nvm-block-bench --help
OPTION            TYPE            DEFAULT   DESCRIPTION（参数说明）                       
  page_size       count           4096      每次 I/O 请求的大小               
  blk_size        count           64        CUDA 线程块（thread block）大小              
  queue_depth     count           16        每个队列的队列深度               
  num_blks        count           2097152   底层数组中的总页数    
  input           path                      用于写入 NVMe SSD 的输入数据集路径
  gpu             number          0         指定使用的 CUDA 设备编号                 
  n_ctrls         number          1         指定 NVMe 控制器的数量  
  reqs            count           1         每个线程发起的请求次数           
  access_type     count           0         访问类型：0->读，1->写，2->混合读写
  pages           count           1024      缓存中的页数            
  num_queues      count           1         每个控制器的队列数     
  random          bool            true      若为 true 运行随机访问基准测试；若为 false 运行顺序访问基准测试
  ratio           count           100       混合访问中读操作所占的百分比
  threads         count           1024      CUDA 线程总数       

```

该程序在初始化期间会打印大量有助于调试的信息，而在输出末尾附近会打印 GPU Kernel 的统计数据，如下所示：

```
Elapsed Time: 169567	Number of Ops: 262144	Data Size (bytes): 134217728
Ops/sec: 1.54596e+06	Effective Bandwidth(GB/S): 0.73717

```

如果你想在 GPU 上运行一个包含大量线程的大型 GPU Kernel（262144 个线程，线程块大小为 64），每个线程向前 2097152 个 NVMe 块发起 1 次随机请求，NVMe I/O 读取大小为 512 字节（`page_size`），使用 128 个深度各为 1024 的 NVMe 队列，可以运行以下命令（注：原示例文字中写为 GPU 5，命令参数为 `--gpu=0`）：

```
sudo ./bin/nvm-block-bench --threads=262144 --blk_size=64 --reqs=1 --pages=262144 --queue_depth=1024  --page_size=512 --num_blks=2097152 --gpu=0 --n_ctrls=1 --num_queues=128 --random=true

```

如果你想运行相同的基准测试，但改为每个线程按顺序访问数组，可以运行以下命令：

```
sudo ./bin/nvm-block-bench --threads=262144 --blk_size=64 --reqs=1 --pages=262144 --queue_depth=1024  --page_size=512 --num_blks=2097152 --gpu=0 --n_ctrls=1 --num_queues=128 --random=false

```

免责声明：我使用的 NVMe SSD 支持 128 个队列，每个队列深度为 1024。不过，即使你的 SSD 支持的队列数和/或队列深度较小，如果你指定了更大的数值，系统也会自动采用你的设备所报告的实际支持数值。

# 示例应用（Example Applications）

我们在多个应用和数据集上对 BaM 进行了评估。其中有限的一部分已在 `benchmarks` 文件夹中公开发布。其他应用（例如数据分析应用）属于专有代码，未予公开。

**微基准测试（Microbenchmarks）** `benchmarks` 文件夹中提供了多个微基准测试。`array` 基准测试评估了结合 BaM 缓存及缺失时访问 SSD 的 `array` 抽象性能；`block` 基准测试类似于 `fio`，用于评估 BaM I/O 栈的性能；`cache` 和 `pattern` 基准测试评估了 BaM 缓存在不同访问模式下的性能；`readwrite` 基准测试评估了向单块 SSD 读写超大规模数据集的性能（尽管 BaM 底层支持多盘，但该测试程序未启用多 SSD 写入）。

**VectorAdd、Scan 与 Reduction** 这些基准测试评估了在给定计算原语下，对超大规模数组执行操作的性能。由于这些应用不是数据依赖型的，其数据集为随机生成。

**图计算基准测试（Graph Benchmarks）** 图计算基准测试的初始实现取自 EMOGI（[https://github.com/illinois-impact/EMOGI](https://github.com/illinois-impact/EMOGI)）。我们使用与 EMOGI 相同的数据集，并通过 `benchmark/readwrite` 程序将其写入 SSD。目前已实现了 BFS、CC、SSSP 和 PageRank 基准测试。其中 BFS 和 CC 工作负载已经过深入研究，而 SSSP 和 PageRank 的研究仍在进行中。

**数据集（Dataset）** 如果你需要获取这些预处理好的数据集，请联系我们。这些数据集非常庞大，我们可以商讨如何共享预处理好的数据。

**你的应用（Your application）** 你可以以任意一个示例基准测试为基础，使用 `bam::array` 抽象来实现自己的应用。如果你在自己的代码库中使用 BaM 时遇到问题，或需要关于如何最佳使用 BaM 的进一步建议，欢迎随时通过 GitHub Issues 联系我们。

#### 致 ASPLOS AOE（工件评估）评审：请参阅 [asplosaoe](https://www.google.com/search?q=./asplosaoe/) 目录，了解如何运行这些应用程序以及预期的输出结果！

# 引用（Citations）

如果你在研究工作中使用了 BaM、其概念或基于 BaM 衍生的代码库，请引用以下文献：

```
@inproceedings{bamasplos,
    author = {Qureshi, Zaid and Mailthody, Vikram Sharma and Gelado, Isaac and Min, Seung Won and Masood, Amna and Park, Jeongmin and Xiong, Jinjun and Newburn, CJ and Vainbrand, Dmitri and Chung, I-Hsin and Garland, Michael and Dally, William and Hwu, Wen-mei},
     title = {GPU-Initiated On-Demand High-Throughput Storage Access in the BaM System Architecture},
     year = {2023},
     booktitle = {Proceedings of the Twenty-Eigth International Conference on Architectural Support for Programming Languages and Operating Systems},
     series = {ASPLOS '23}
}

@phdthesis{phdthesis1,
  title={Infrastructure to Enable and Exploit GPU Orchestrated High-Throughput Storage Access on GPUs},
  author={Qureshi, Zaid},
  year={2022},
  school={University of Illinois Urbana-Champaign}
}

@phdthesis{phdthesis2,
  title={Application Support And Adaptation For High-throughput Accelerator Orchestrated Fine-grain Storage Access},
  author={Mailthody, Vikram Sharma},
  year={2022},
  school={University of Illinois Urbana-Champaign}
}


```

# 致谢（Acknowledgement）

本代码库构建于 Jonas Markussen 的开源代码库之上，该代码库位于[此处](https://github.com/enfiskutensykkel/ssd-gpu-dma)。
我们在其代码库的基础上进行了增强，增加了更多错误检查、修复了内存对齐问题，并提升了存在大量并发请求时的性能，使其更加健壮。

我们在代码库中新增了允许任意 GPU 线程独立访问 NVMe 设备上任意位置的功能。为此，我们开发了高吞吐并发队列。

此外，我们还增加了让应用程序同时使用多块 NVMe SSD 的支持。

为了减轻程序员的负担，我们开发了诸如数组抽象（array abstraction）和数据缓存层等抽象，使程序员能够按照习惯的方式编写 GPU 代码，而库会自动检查访问是否命中缓存；若未命中，则自动从 NVMe 设备获取所需数据。
所有这些特性都以仅头文件库（header-only library）的形式开发在 [`include`](https://www.google.com/search?q=./include/) 目录中。
这些头文件可以直接在 CUDA C/C++ 应用程序代码中使用。

2025 年 4 月 27 日更新：
我们还要感谢 Cognition Labs 为 BaM 代码库创建了 DeepWiki！

# 贡献指南（Contributions）

更多详情请查阅 [Contribution.md](https://github.com/ZaidQureshi/bam/blob/master/CONTRIBUTION.md) 文件。