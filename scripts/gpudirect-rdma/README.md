# GeForce GPUDirect RDMA 实施手册

## 参考文档

- RTX 3090 的 BAR1 实验、驱动补丁和专用测试程序。[mcornea 的仓库与构建说明](https://github.com/mcornea/geforce-gpudirect-rdma/tree/a70279a3fdfbaeaa0f1e9bd4089ca2ae7cb4e6f8)
- RTX 5090 的 DMA-BUF 实验、CUDA 接口和跨机 NCCL 验收。[Harry Chen 的实验记录](https://harrychen.xyz/2026/05/20/enable-gpudirect-rdma-on-rtx-5090/) · [配套 Gist](https://gist.github.com/Harry-Chen/0d8c941e80c84e5482a46e3f5bcdb63d)
- NVIDIA 官方构建与版本匹配说明、接口语义和跨机工具。[开放内核模块](https://github.com/NVIDIA/open-gpu-kernel-modules) · [驱动安装指南](https://docs.nvidia.com/datacenter/tesla/driver-installation-guide/kernel-modules.html) · [GPUDirect RDMA](https://docs.nvidia.com/cuda/gpudirect-rdma/) · [perftest](https://github.com/linux-rdma/perftest)
- RTX 3090 构建所用的源码版本。[原作者技术说明](https://remote-lab.net/enabling-gpudirect-rdma-on-geforce-gpus) · [570.133.07 内核模块](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/570.133.07) · [perftest 基线](https://github.com/linux-rdma/perftest/tree/4f48008d93f9cbed1b14e1048337f70618297417)
- RTX 4090 构建所用的源码版本。[590.48.01 内核模块](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/590.48.01)
- 本项目的双 RTX 4090 系统默认配置、验收结果和回滚入口。[n20 实施记录](#n20)

## 工作原理与路线选择

GPUDirect RDMA 让网卡通过 PCIe 直接读取或写入应用分配的 GPU 显存，省去载荷在主机内存中的中转拷贝。CPU 仍负责建立连接、提交工作请求和检查完成状态。一次跨机 GPU 到 GPU 的写入依次经过发送端显存、发送端网卡、网络、接收端网卡和接收端显存。

**开启的核心是显存注册。** CUDA 指针属于进程的 GPU 虚拟地址空间。应用需要指定缓冲区、长度和读写权限，由 GPU 驱动与网卡驱动建立 DMA 映射，并由 verbs 返回已注册的内存区域（MR）。网卡据此执行传输。应用须在提交前同步生产数据的 GPU 工作，传输完成后再让消费者读取，并在释放显存前注销 MR。

- **RTX 4090 / 5090 的 DMA-BUF 路线。** 在本文覆盖的构建中，适配的 `libcuda` 向应用开放显存导出接口。应用调用 `cuMemGetHandleForAddressRange` 得到代表这段显存的文件描述符，再调用 `ibv_reg_dmabuf_mr` 向网卡注册。开放内核模块负责导出和映射，应用也须选择 DMA-BUF 路径。能力位、实际导出、注册、传输完成和数据正确性可以逐步验证。
- **RTX 3090 的 BAR1 路线。** BAR1 是 PCIe 设备访问部分显存的地址窗口。此案例使用适配的开放模块和 `nvidia-peermem`，由专用 perftest 为其分配的显存创建对等映射，然后使用 `ibv_reg_mr` 注册 GPU 地址。复现这一案例需要构建驱动端和应用端两部分。

迁移时先完成[准备与备份](#prepare)，再选择下表中的一路。需要设置系统默认时使用[持久化步骤](#install)，撤销变更时使用[回滚步骤](#rollback)。

| 目标卡 | 执行路线 | 已有验证 |
|---|---|---|
| RTX 3090 | 完成下方准备，然后按 [3090 步骤](#bar1) 编译驱动及专用 perftest | 上游在 ConnectX-4 Lx 上验证了 GPU 内存 RDMA WRITE；应用需实现同样的注册流程 |
| RTX 4090 | 完成下方准备，按 [DMA-BUF 步骤](#dmabuf) 试用并设置默认 | n20 两张卡均通过 2 MiB 显存 RDMA 读写及逐字节校验 |
| RTX 5090 | 同一 [DMA-BUF 步骤](#dmabuf) 中有 5090 的起始环境和 NCCL 验收 | 作者报告三机 24 卡测试；本项目的本机实测型号为 4090 |
| 其他型号 | 先用原厂驱动执行下方基线，再按实际支持的注册接口选择路线 | 以上三个案例只为列出的硬件和版本提供依据 |

<a id="prepare"></a>

## 通用准备与备份

### 在每台目标机识别设备


将本目录整体复制到目标机，进入目录后，在同一个 Bash 会话中按顺序操作。以下安装与回滚命令以 **x86-64 Ubuntu、initramfs-tools、已有可用 NVIDIA 驱动** 为例。驱动、GSP 固件和用户态组件须按所选路线准备。若要更换整套发行版驱动包，先创建包含根卷与 /boot 的可恢复系统快照，或保留原版安装包；下文文件级备份用于回退本手册直接改动的文件。

```bash
set -euo pipefail
guide=$PWD
work=$(mktemp -d "$HOME/gdr-$(hostname -s)-XXXXXXXX")
kernel=$(uname -r)
nvidia-smi --query-gpu=index,uuid,name,pci.bus_id,driver_version --format=csv
cat /proc/driver/nvidia/version
nvidia-smi topo -m
rdma link
ibv_devinfo
ip -br addr
if command -v show_gids; then show_gids; fi
```

选择状态 ACTIVE 的端口。RoCE 使用本机 RDMA 接口地址对应的 GID 索引，两端分别选择。缺少 show_gids 时查看该端口的 sysfs 表。优先测试与 GPU 拓扑距离最近的网卡，然后测试业务实际使用的每一对 GPU 和端口。

```bash
# 以下是 n20 的示例值，按目标机替换。
nic=mlx5_1
port=1
gid=3
cuda_inc=/usr/local/cuda-12.8/targets/x86_64-linux/include
export CUDA_INCLUDE_DIR="$cuda_inc"
p=/sys/class/infiniband/$nic/ports/$port
cat "$p/state" "$p/link_layer" "$p/gids/$gid"
cat "$p/gid_attrs/types/$gid" "$p/gid_attrs/ndevs/$gid"
```

<a id="baseline"></a>

### 建立主机内存和 GPU 基线

Ubuntu 使用发行版 RDMA 栈的机器，可用下面命令装开发依赖。已部署 MLNX_OFED 的集群使用与其匹配的 verbs 开发包和内核头文件。CUDA Toolkit 应提供真实的 cuda.h，运行时使用目标机驱动提供的 libcuda。

```bash
sudo apt-get install build-essential git pkg-config autoconf automake libtool \
    libibverbs-dev librdmacm-dev libibumad-dev libpci-dev rdma-core \
    ibverbs-utils initramfs-tools "linux-headers-$kernel"
test -r "$cuda_inc/cuda.h"
cc -O2 -Wall -Wextra -I"$cuda_inc" "$guide/verify.c" -o "$work/verify" -libverbs -lcuda -ldl
"$work/verify" host "$nic" "$port" "$gid" | tee "$work/host.log"
nvidia-smi --query-gpu=uuid --format=csv,noheader > "$work/uuids"
while read -r uuid; do
    CUDA_VISIBLE_DEVICES="$uuid" "$work/verify" cuda "$nic" "$port" "$gid"
done < "$work/uuids"
```

主机对照应出现 RDMA READ PASS 和 RDMA WRITE PASS。先用现有配置执行一次目标路线的显存验收；对 DMA-BUF 使用下行命令。如果每张目标卡均已通过，直接做业务或跨机验证即可。请记录探测命令的退出状态；返回非零时，继续备份并进入相应型号的开启步骤。

```bash
uuid=$(head -n1 "$work/uuids")
rc=0
CUDA_VISIBLE_DEVICES="$uuid" "$work/verify" gpu "$nic" "$port" "$gid" || rc=$?
printf 'GPU 基线退出码 %d\n' "$rc"
```

### 更改系统前备份

在原始驱动可用时执行。记录目标库、五个模块的实际位置及完整启动镜像。下列默认安装步骤适用于 modinfo 定位到普通未压缩 .ko 文件的机器；使用签名模块、压缩模块或发行版专用引导工具的主机，用对应发行版的签名和打包流程安装。Secure Boot 启用时让目标机信任的密钥签署新模块。

```bash
kmods=(nvidia nvidia-modeset nvidia-uvm nvidia-drm nvidia-peermem)
lib=$(ldconfig -p | awk '/libcuda.so.1 .*x86-64/ && !p {p=$NF} END {print p}')
lib=$(realpath -e "$lib")
vault=$(sudo mktemp -d /var/backups/gdr-XXXXXXXX)
printf '%s\n' "$vault" > "$work/vault"
paths=("$lib" "/boot/initrd.img-$kernel")
for m in "${kmods[@]}"; do paths+=("$(realpath -e "$(modinfo -n "$m")")"); done
printf '%s\n' "${paths[@]}" > "$work/original-paths"
sudo sha256sum "${paths[@]}" | sudo tee "$vault/original.sha256" >/dev/null
sudo tar -C / -cpf "$vault/original.tar" -- "${paths[@]#/}"
sudo tar -C / -df "$vault/original.tar"
sudo sh -c 'cd "$1" && sha256sum original.tar > archive.sha256' sh "$vault"
dpkg-query -W > "$work/packages.tsv"
printf '工作目录 %s\n回滚备份 %s\n' "$work" "$vault"
```

记录这两个绝对路径，重启后可用。保存好工作目录与备份路径后，继续执行所选型号的开启步骤。

<a id="dmabuf"></a>

## 开启 RTX 4090 与 RTX 5090 的 DMA-BUF 路径

**4090** 可按 n20 的组合复现：官方开放内核模块 590.48.01，同版用户态驱动和 GSP 固件，CUDA 12.8 头文件编译验收工具。**5090** 作者使用驱动 590.48.01、CUDA 13.1，实验前已配置 PCIe P2P；新机器应单独验收 GPU 与网卡之间的传输。两者都走 CUDA 导出文件描述符、网卡注册 DMA-BUF 的路径。该路径可独立于 nvidia-peermem 使用。

### 临时加载和逐卡验收

先执行[主机对照、依赖安装和备份](#prepare)。确认用户态已是目标版本。若已加载对应版本的开放模块，可直接生成试验库。需要暂时切换模块时，在可中断 GPU 作业的维护窗口编译。确认 GPU、图形服务和其他内核客户端已释放设备，然后使用正常卸载；保留远程控制台。

```bash
git clone --depth 1 --branch 590.48.01 https://github.com/NVIDIA/open-gpu-kernel-modules.git "$work/open"
make -C "$work/open" -j"$(nproc)" modules
build="$work/open/kernel-open"
modinfo -F vermagic "$build/nvidia.ko"
# 首字段须与 uname -r 一致；启用模块签名校验的机器先签名。
for m in nvidia_peermem nvidia_drm nvidia_modeset nvidia_uvm nvidia; do
    if [[ -d /sys/module/$m ]]; then sudo rmmod "$m"; fi
done
sudo insmod "$build/nvidia.ko"
if [[ ! -d /sys/module/nvidia_uvm ]]; then sudo insmod "$build/nvidia-uvm.ko"; fi
cat /proc/driver/nvidia/version
nvidia-smi -L
```

检查版本输出包含 Open Kernel Module，且 nvidia-smi 列出所有目标 GPU。对两种显卡，均从**目标机原库**生成副本。prepare.sh 核对已识别的 x86-64 构建及原文件 SHA-256。出现其他构建时，保留备份；如需分析版本匹配，可对作者的 Gist 使用 `python3 auto_patch_libcuda_dmabuf.py --src "$lib" --dry-run`。脚本定位到候选位置仍需另行验证该构建。已默认启用的机器直接执行后文的系统默认复验。

```bash
run="$work/trial-run"
"$guide/prepare.sh" "$run"
"$guide/validate.sh" "$run" "$nic" "$port" "$gid"
cat "$run/passed-uuids"
```

验收日志应显示实际加载 trial 下的库、DMA-BUF export PASS、target MR registration PASS，以及 2 MiB 的 RDMA READ PASS 和 RDMA WRITE PASS。按目标 GPU UUID 核对。仅对已通过卡使用作业入口，例如：

```bash
uuid=$(head -n1 "$run/passed-uuids")
"$guide/run-job.sh" "$run" "$uuid" "$work/verify" gpu "$nic" "$port" "$gid"
```


完成作业级验收后，可直接使用作业入口，或继续[设置系统默认](#install)。

<a id="bar1"></a>

## 开启 RTX 3090 的 BAR1 路径

作者在 RTX 3090 和 ConnectX-4 Lx 上验证了 25GbE RDMA WRITE。这条路线需要内核模块与参与通信的进程配合。专用 perftest 在进程内建立显存映射并用 verbs 注册 GPU 地址，因此安装内核模块后，普通 NCCL 或其他应用仍需各自验证。

### 配齐两端的版本并编译

在两台机器分别执行[通用准备与备份](#prepare)。记录当前 BAR1 大小（nvidia-smi -q -d MEMORY）、PCIe 拓扑、RDMA 栈及固件版本。先安装适配本机网卡的 RDMA 栈，再编译 nvidia-peermem。保留原系统快照，以便恢复跨版本更换的驱动包。上游列出的内核源码为 570.133.07，用户态先决条件列为 570.133.20。NVIDIA 的模块构建说明要求使用匹配的用户态与 GSP 固件；部署时以可正常运行 nvidia-smi 和 CUDA 的一致版本组合为基础。下面固定补丁的源码基线，其他驱动版本需另行适配。

```bash
git clone https://github.com/mcornea/geforce-gpudirect-rdma.git "$work/patches"
git -C "$work/patches" checkout --detach a70279a3fdfbaeaa0f1e9bd4089ca2ae7cb4e6f8
git clone --depth 1 --branch 570.133.07 https://github.com/NVIDIA/open-gpu-kernel-modules.git "$work/open"
for patch in "$work/patches"/0[12]-*.patch; do
    git -C "$work/open" apply --check "$patch"
    git -C "$work/open" apply "$patch"
done
make -C "$work/open" -j"$(nproc)" modules
build="$work/open/kernel-open"
modinfo -F vermagic "$build/nvidia.ko"
modinfo -F depends "$build/nvidia-peermem.ko"
```

构建含 GPU 注册逻辑的 perftest。下面的版本已核对补丁涉及的三个源码文件，补丁可应用。两端使用相同提交和构建参数。

```bash
git clone https://github.com/linux-rdma/perftest.git "$work/perftest"
git -C "$work/perftest" checkout --detach 4f48008d93f9cbed1b14e1048337f70618297417
(
    cd "$work/perftest"
    patch="$work/patches/03-perftest-gpudirect-geforce.patch"
    git apply --check "$patch"
    git apply "$patch"
    ./autogen.sh
    CUDA_H_PATH="$cuda_inc/cuda.h" ./configure
    make -j"$(nproc)"
    ./ib_write_bw --help | grep -- --use_cuda
)
```

### 在维护窗口临时加载

排空 GPU 作业和图形服务。确认新模块 vermagic 对应本机内核；要求签名的机器须先完成签名。以下只切换当前运行的模块。保留原始启动配置，便于先验收再决定是否部署。

```bash
for m in nvidia_peermem nvidia_drm nvidia_modeset nvidia_uvm nvidia; do
    if [[ -d /sys/module/$m ]]; then sudo rmmod "$m"; fi
done
sudo insmod "$build/nvidia.ko" NVreg_OpenRmEnableUnsupportedGpus=1
if [[ ! -d /sys/module/nvidia_uvm ]]; then sudo insmod "$build/nvidia-uvm.ko"; fi
sudo modprobe ib_core
sudo insmod "$build/nvidia-peermem.ko"
cat /proc/driver/nvidia/version
nvidia-smi -L
lsmod | grep nvidia_peermem
```

### 两机显存收发与验收

使用刚编译的二进制。每端按自身枚举设置 GPU 索引，GPUDIRECT_GPU 与 --use_cuda 取同一值。以下为 RoCE，server_ip 填服务端实际可达地址。

```bash
# 服务端先执行，在该终端等待客户端
gpu=0
GPUDIRECT_GPU="$gpu" "$work/perftest/ib_write_bw" -d "$nic" -i "$port" -x "$gid" --use_cuda="$gpu"
```

```bash
# 客户端另开终端，使用其本机 work、nic、port、gid
gpu=0
GPUDIRECT_GPU="$gpu" "$work/perftest/ib_write_bw" -d "$nic" -i "$port" -x "$gid" --use_cuda="$gpu" "$server_ip"
```

验收时保存两端 GPU ready、Enabled/P2P 对象创建记录及完成的带宽表。交换两台机器的角色再执行，覆盖另一块卡作为写入目标。要验收 RDMA READ，两端改用同一构建的 ib_read_bw。带宽反映完成的传输；有内容完整性要求的应用应另外校验发送与接收的数据。此 3090 流程依据上游实验，本项目没有 3090 实机验收数据。

<a id="install"></a>

## 将已验收的配置设为系统默认

### 安装本机编译的模块

两条路线共用这一步。`build` 必须指向刚在目标机通过验收的那套模块。若 DMA-BUF 路线沿用已安装的同版本开放模块，直接进入下一小节。以下命令对应已备份的未压缩 `.ko` 文件。

```bash
for m in "${kmods[@]}"; do
    dest=$(realpath -e "$(modinfo -n "$m")")
    test "${dest##*.}" = ko
    grep -Fx "$dest" "$work/original-paths"
    test -s "$build/$m.ko"
done
for m in "${kmods[@]}"; do
    dest=$(realpath -e "$(modinfo -n "$m")")
    sudo install -m 644 "$build/$m.ko" "$dest.gdr-new"
    sudo mv -fT "$dest.gdr-new" "$dest"
done
sudo depmod "$kernel"
sudo update-initramfs -u -k "$kernel"
```

### RTX 4090 / 5090 安装已验收的 libcuda

替换库之前，逐行比对所有目标卡和验收清单。以下示例要求本机全部 GPU 通过。更换时用同目录临时文件和原子改名，已有进程可在维护窗口退出，新启动的普通进程使用新库。

```bash
diff -u <(sort "$work/uuids") <(sort "$run/passed-uuids")
(cd "$run/trial" && sha256sum -c SHA256SUMS)
cmp "$lib" "$run/backup/$(basename "$lib")"
sudo install -m 644 "$run/trial/$(basename "$lib")" "$lib.gdr-new"
sudo mv -fT "$lib.gdr-new" "$lib"
sudo ldconfig
```

### RTX 3090 设置模块参数和开机加载

在两端保留各自的原版用户态驱动和专用 perftest。确认以下配置名可用，再执行。

```bash
opts=/etc/modprobe.d/geforce-gdr-3090.conf
autoload=/etc/modules-load.d/geforce-gdr-3090.conf
test ! -e "$opts"
test ! -e "$autoload"
printf '%s\n' 'options nvidia NVreg_OpenRmEnableUnsupportedGpus=1' | sudo tee "$opts" >/dev/null
printf '%s\n' nvidia-peermem | sudo tee "$autoload" >/dev/null
sudo update-initramfs -u -k "$kernel"
```

在维护窗口重启后，按 [3090 两机验收](#bar1)逐卡复测。

### RTX 4090 / 5090 验证系统默认与跨机通信


```bash
while read -r uuid; do
    env -u LD_LIBRARY_PATH -u LD_PRELOAD CUDA_VISIBLE_DEVICES="$uuid" VERIFY_LIB="$lib" \
        "$work/verify" gpu "$nic" "$port" "$gid"
done < "$work/uuids"
```

在计划内重启后，恢复工作目录、端口、GID 和 lib 变量并再次执行。跨机时，两端安装同版支持 CUDA DMA-BUF 的 perftest，检查 `ib_write_bw --help` 含下列两个 CUDA 参数。先在服务端运行第一行，再在客户端运行第二行。两端分别设置本机设备参数和 CUDA GPU 索引，客户端设置 server_ip 为可达的服务端地址。用 ib_read_bw 再做一轮。

```bash
# 服务端
ib_write_bw -d "$nic" -i "$port" -x "$gid" --use_cuda=0 --use_cuda_dmabuf
# 客户端
ib_write_bw -d "$nic" -i "$port" -x "$gid" --use_cuda=0 --use_cuda_dmabuf "$server_ip"
```

NCCL 作业可设置 NCCL_DEBUG=INFO，并检查跨节点收发通道是否出现 NET/IB 与 GDRDMA，再记录业务吞吐。GPU 间 P2P 的日志描述同机路径。仅在明确需要跨 NUMA 试验时按拓扑测试 NCCL_NET_GDR_LEVEL=SYS。

<a id="n20"></a>

## n20 双 RTX 4090 验收记录（2026-11-25）

n20 在内核 5.15.0-140-generic 使用 590.48.01 开放内核模块和同版适配 libcuda，普通进程可直接通过 DMA-BUF 注册 GPU 显存。活动网口 mlx5_1/1 使用 RoCE v2、GID 3，速率 25 Gb/s。

| GPU | GPU UUID | 与网卡拓扑 | 默认配置下逐字节校验 |
|---|---|---|---|
| 0 | GPU-3cefd018-653f-952e-c55d-bbc70cb788a4 | NODE | 2 MiB RDMA READ、WRITE 均通过 |
| 1 | GPU-0407188c-af60-27bc-72de-f9ec6d1f6d55 | SYS | 2 MiB RDMA READ、WRITE 均通过 |

两张卡都通过显存导出和网卡注册。普通用户复验时清除了 LD_LIBRARY_PATH 和 LD_PRELOAD，并确认加载系统库。当前内核的启动镜像已更新。该次验收覆盖本机双端点传输。[系统默认安装及逐卡验收日志](/home/lxy/gpudirect-rdma/n20-peer-20261125-171533-gpN6/default.log)

<a id="bam-nvme"></a>

## 扩展示例：BaM 如何让本地 PM173X 直读到 RTX 4090 显存

网络 RDMA 和 BaM 共用显存导出这一步。网卡通过 `ibv_reg_dmabuf_mr` 注册显存。BaM 则把导出的 DMA-BUF 交给本地 NVMe 控制器，并在 NVMe 读命令中指定目标显存页。这条存储路径使用 BaM 的 `libnvm`，独立于 NVIDIA `cuFile`。[Linux DMA-BUF 文档](https://docs.kernel.org/driver-api/dma-buf.html)

以 n20 在 2026-11-30 的 GPU 0 日志为例，`pages_dma` 打印了同一缓冲区的两个地址。`0x7f54d6c50000` 是作业使用的 CUDA 虚拟地址，`0x3affe0430000` 是 PM173X 在该次映射中访问首个缓冲页的 DMA 地址。NVMe 读命令用 LBA 指定**读盘的位置**，用 PRP（物理区域页指针）指定**读出的数据写入哪些内存页**。驱动每次建立映射时取得 DMA 地址，其有效期限于对应设备和映射，迁移时无需填写地址。[实测日志](/home/lxy/bam-runs/pm173x-20261130/fix-gpu-0.log)

1. BaM 用户态库在需要备用注册路径时调用 `cuMemGetHandleForAddressRange`，将目标显存导出为文件描述符，再通过 `NVM_MAP_DMABUF` 交给内核模块。[用户态实现](../../src/linux/device.cpp)
2. 模块调用 `dma_buf_attach` 将缓冲区关联到 PM173X 的 PCI 设备，调用 `dma_buf_map_attachment` 获取各段的 DMA 地址，并按 64 KiB GPU 页返回地址。BaM 再按控制器页大小生成 `ioaddrs[]`，用于填写 NVMe 命令的 PRP。[设备映射](../../module/pci.c) · [控制器页地址](../../src/dma.cpp) · [NVMe 命令](../../include/page_cache.h)

n20 使用单个 PM173X（`max_num_ctrls=1`）。两张 RTX 4090 分别完成同一段 16 MiB 内容验收。每批读取前将目标显存填为 `0xA5`，两张卡的输出均与独立主机缓冲区的读盘结果逐字节一致。GPU 0 还通过 BaM 写入了 160 KiB 的图边表，主机独立读回并校验了全部边。控制器交还系统 `nvme` 驱动的步骤见[绑定与回滚记录](/home/lxy/bam-runs/pm173x-20261130/RESULT.md)。

### 在 n20 上复现图应用

参考仓库的 [ASPLOS 复现说明，Goal 1 和 Goal 4](../../asplosaoe/README.md)。下面的脚本使用 n20 已构建的单盘版本、四个 NVMe 队列和 4 KiB 页。每次运行保存一套独立日志。`run-read.sh` 仅读 SSD。`run-graph.sh` 会在指定的 PM173X 上临时写入数据，运行前核对 PCI 绑定和 SSD 序列号。

```bash
cd /home/lxy/bam-runs/pm173x-20261130
cmake --build build --target array-benchmark bfs-benchmark cc-benchmark -j6
sudo bash phase2/run-read.sh
sudo bash phase2/run-graph.sh
```

合成图由两个互不相连的十维超立方体构成，共 2,048 个顶点、20,480 条有向边。顶点索引保存在主机上，GPU 按需从 PM173X 读取边表。两张卡各自运行 BFS 和连通分量（CC）各两次。BFS 从顶点 1 出发，用 11 轮完成遍历，CC 均返回 2 个分量，与 CPU 参考值一致。BFS 首轮读取 20 页，CC 首轮读取 40 页，两个程序的第二次运行均从 BaM 页缓存取得全部边。该 BFS 程序输出迭代轮数，此处未逐顶点比对距离。论文中的 MOLIERE_2016 和 GAP-kron 大图需要另行复现。[图生成与 CPU 校验](/home/lxy/bam-runs/pm173x-20261130/phase2/graph.py) · [应用与恢复日志](/home/lxy/bam-runs/pm173x-20261130/phase2/graph-0gITDp/session.log)

写盘范围为命名空间 1、从 1 GiB 开始的连续 160 KiB。脚本先将该范围及其前后各 4 KiB 保存到 SATA 盘，再写入边表并从主机端逐字节检查。退出时从 `original.bin` 写回原内容，刷新 SSD，独立读回全部 168 KiB 与 `before.bin` 比较。本次日志已记录 `RESTORE VERIFIED`。跨主机迁移时应重新识别控制器、逻辑块大小、备份位置和可用写入区间，脚本中的序列号与偏移仅适用于 n20。[备份、执行与恢复脚本](/home/lxy/bam-runs/pm173x-20261130/phase2/run-graph.sh)


<a id="rollback"></a>

## 回滚方法

| 本次改动 | 恢复方式 |
|---|---|
| 仅通过 run-job.sh 指定用户态库 | 退出作业，用普通进程执行 CUDA 基线测试 |
| 仅临时加载内核模块 | 排空 GPU 作业，在维护窗口重启原内核，核对加载的模块版本 |
| 已安装为系统默认 | 使用目标机本次备份恢复。3090 先撤销新增配置 |
| n20 的 2026-11-25 部署 | 使用本节末尾的 n20 专用恢复脚本 |

### RTX 3090 撤销开机配置

若已创建上文两个配置文件，先从本机工作目录读取备份位置，移走本次新增文件，再执行下一步。

```bash
vault=$(cat "$work/vault")
sudo mv /etc/modprobe.d/geforce-gdr-3090.conf "$vault/3090-modprobe.disabled"
sudo mv /etc/modules-load.d/geforce-gdr-3090.conf "$vault/3090-autoload.disabled"
```

### 从本机归档恢复系统默认配置


排空 GPU 作业并停止使用 GPU 的服务，在**制作备份的机器**恢复。选择当时的工作目录，确认当前内核与 original-paths 中的 initrd 版本一致。以下命令适用于本手册的原位文件安装。若单独变更过驱动软件包，应先恢复原版本软件包和固件，或恢复变更前的整机快照。

```bash
# 新会话先将 work 设为准备阶段输出的实际目录。
vault=$(cat "$work/vault")
kernel=$(uname -r)
grep -Fx "/boot/initrd.img-$kernel" "$work/original-paths"
sudo sh -c 'cd "$1" && sha256sum -c archive.sha256' sh "$vault"
sudo tar -C / -xpf "$vault/original.tar"
sudo sha256sum -c "$vault/original.sha256"
sudo depmod "$kernel"
sudo ldconfig
# 维护窗口内重启，选择刚恢复的内核。
sudo systemctl reboot
```

启动后检查 uname -r、cat /proc/driver/nvidia/version、nvidia-smi -L，对照原始清单复核哈希，逐卡运行 verify 的 cuda 模式，确认普通 CUDA 分配与拷贝。若需从救援环境恢复，将原系统根卷和独立 /boot 挂载到同一目标树，在该系统的 chroot 中恢复归档并对**备份内核版本**执行 depmod。n20 的历史备份采用另一种格式，使用 [n20 专用回滚说明](#restore-n20)。

<a id="restore-n20"></a>

### 从 n20 原始备份恢复


原始 libcuda、五个内核模块、启动镜像和校验清单位于 /var/backups/gpudirect-rdma-n20-20261125/。在 n20 排空作业、确认仍处于本记录的内核与驱动版本后，从本文档所在目录执行：

```bash
sudo ./restore-n20.sh
sudo systemctl reboot
```

重新进入 n20 后复核 uname -r、cat /proc/driver/nvidia/version 和 nvidia-smi -L。原始库与备份应逐字节一致，再按[主机基线](#baseline)对两张卡执行 cuda 模式，确认分配及数据拷贝。

```bash
sudo cmp /var/backups/gpudirect-rdma-n20-20261125/libcuda.so.590.48.01 \
    /usr/lib/x86_64-linux-gnu/libcuda.so.590.48.01
```
