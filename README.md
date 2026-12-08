# C++ 操作系统实验

[系统调用定义](abi.h) · [clone 共享语义验收](tests/clone.c)

一个 xv6 风格的多核类 Unix 教学系统。C++ 内核管理调度、内存和文件系统，GCC 编译的 ELF 程序在 QEMU x86-64 上运行。

在 WSL/Linux x86-64 中，从 `os-lab` 目录运行下面的命令。

```sh
make shell smp=4      # 启动交互 shell
make check-all        # 多核 L1–L3、I/O、权重、日志恢复、shell、内存模型和网络
make check-net smp=4  # 单独跑网络验收，保存 build/kernel/echo.pcap
```

第一次读代码，直接打开 [kernel_main](kernel/main.cpp)，从 `pmm::init(memory)` 往下看。到这里 CPU 已能执行 64 位 C++，栈和串口都已就绪，`memory` 是交给物理页分配器的地址范围。

`make image` 生成 `build/kernel/os-lab.iso`。QEMU 从光盘启动 GRUB，GRUB 装载 `kernel.bin`，由启动汇编和 AM 把控制权交给 `kernel_main`。在终端里会依次看到 `GRUB: loading os-lab (cpus=4 shell)`、`C++ kernel: standalone QEMU AM` 和 `os>`。调试符号在同目录的 `kernel.elf`。`make run smp=4` 用同一张光盘和独立测试盘快照运行自测。

构建需要 GCC/G++、GNU binutils、Make、Python 3 和 QEMU。Ubuntu 上制作 BIOS 引导光盘还需 `sudo apt install grub-common grub-pc-bin xorriso`。

在 `os>` 中可以试 `echo hello >note`、`cat note | wc`、`ls` 和 `exit`。`make shell` 使用 `build/kernel/disk.raw`，在下一次启动时可以继续读之前的文件。自动验收使用快照或临时磁盘。

### 在 VS Code 读内核

在 WSL 的本仓库目录执行 `make -j4 compdb`，然后 `code .`，窗口左下角应显示 WSL。首次配置需要 WSL 里的 `clangd`、`bear` 和远程端的 clangd 扩展。Make 用 Bear 记录内核、用户程序和宿主模型各自的实际编译命令，写入 `build/compile_commands.json`。调整编译选项或加入新的源文件后，重新执行同一条命令即可。

从 [kernel/main.cpp](kernel/main.cpp) 的 `trap` 开始。悬停在 `am::Context` 看寄存器现场、页表根和内核栈顶的含义。在 `save_context` 和 `select_next` 上按 F12，可分别看到保存当前任务和选择下一个任务的实现。回调返回哪个上下文，AM 就从哪个上下文继续执行。[AM 接口](am/am.hpp) · [调度器](kernel/task/scheduler.cpp)

### 在自己的 OS 里写程序，让宿主机访问结果

从 WSL 运行 `make net-shell smp=4`。在 `os>` 输入 `kilo square.bas`，输入下面四行，用 Ctrl-S 保存、Ctrl-Q 退出。Ctrl-F 可以搜索。这个 Kilo 使用 80×24 的 ANSI 串口终端。

```basic
10 for i = 1 to 4
20 print i*i
30 next i
40 end
```

在 guest 中运行：

```sh
ubasic square.bas
ubasic square.bas >board.txt
guestbook board.txt
```

第一个命令打印 1、4、9、16。第二个命令将结果写入留言板文件。启动服务后，在另一个 WSL 终端运行：

```sh
curl http://127.0.0.1:18080/
curl --data-binary 'hello from WSL' http://127.0.0.1:18080/
curl http://127.0.0.1:18080/
```

最后一次读取应多出一行 `hello from WSL`。回到 QEMU 按小写 `q` 停止服务，再运行 `cat board.txt` 或用 Kilo 打开它。重启后继续使用同一块磁盘即可保留留言；再次执行带 `>` 的命令会覆盖它。

宿主回环 TCP 18080 转发到 guest 7000。GET 读取命令行指定的普通文件，POST 将一条最多 512 字节的文本作为一行追加；文件名由 guest 操作者选择。服务依次处理连接，POST 需提供 Content-Length，完整正文收到后才写入。浏览器可直接查看根路径，发留言可以用 curl。[服务源码](user/guestbook.c)

Kilo 的行编辑、搜索和 ANSI 绘制取自上游，终端输入改接串口及 `poll`，保存使用 guest 文件系统的截断与分段写入。uBASIC 保留上游词法分析和逐行解释，使用小写关键字、行号和 32 位整数。两个程序按需共用建立在 `sbrk` 上的用户态内存分配器；导入版本和许可证保存在源码旁。[Kilo 上游版本](https://github.com/antirez/kilo/tree/323d93b29bd89a2cb446de90c4ed4fea1764176e) · [uBASIC 上游版本](https://github.com/adamdunkels/ubasic/tree/cc07193c231e21ecb418335aba5b199a08d4685c) · [用户态适配](user/ports/runtime.c)

`make check-apps smp=4` 需要 WSL 中的 curl。测试在临时磁盘上启动两次 QEMU，模拟 Kilo 按键、执行 BASIC、从宿主通过 TCP 读写留言，再检查正常重启后数据仍在。[端到端测试](tests/apps.py)

运行 `ps` 可以查看 PID、TID、最近运行的 CPU、任务状态和累计记账的 TSC 计数。快照在调度锁内采集，包含仍存活的用户线程。运行 `futex_demo` 可以观察两个线程通过 release/acquire 发布和读取一条消息。

运行 [sync_demo](user/sync_demo.c) 可以观察私有 futex 上的[用户态同步库](user/sync.h)。普通 mutex 无竞争时只用原子操作，竞争时比较并等待，解锁时最多唤醒一个竞争者。条件变量的 wait、signal 和 broadcast 约定持同一把 mutex；wait 会在睡眠前释放锁、返回前重新持锁，调用者用 while 检查谓词。示例验证三个竞争者确实阻塞、共享计数精确，以及没有数据的通知、单个通知与广播。

添加用户程序时，在 `user/` 写 `mytool.c`，包含 `lib.h` 并定义 `main`。运行 `make shell smp=4 EXTRA_APPS=mytool` 后，在 `os>` 输入 `mytool`。GCC 直接生成 x86-64 对象，链接脚本生成 ELF，打包器只把 ELF 放进启动镜像。`uptime.c` 是一个现成的例子。

## 代码分块

| 路径 | 负责什么 | Linux/xv6 对照 |
| --- | --- | --- |
| `boot/` | [grub.cfg](boot/grub.cfg) 指定装载的内核和参数。[启动核入口](boot/x86_64/boot.S) 建立 64 位环境后调用 AM。[链接脚本](boot/x86_64/link.ld) 决定镜像布局。 | 引导器配置与架构早期启动代码。 |
| `am/` 和 `am/x86_64/qemu/` | [am_boot](am/x86_64/qemu/platform.cpp) 把 Multiboot 信息转换为内核使用的内存范围。运行时 AM 负责[其他 CPU 的启动](am/x86_64/qemu/ap_start.S)、中断、页表和设备访问。 | 架构相关接口、MMU 和底层设备驱动。 |
| `kernel/` | [main.cpp](kernel/main.cpp) 初始化内核、选择启动的用户程序，分派 trap 并把选中的 `Context` 交回 AM。[sync.hpp](kernel/sync.hpp) 放 IRQ-safe 自旋锁。 | 启动流程、通用 trap 分派与 `spin_lock_irqsave`。 |
| `kernel/mm/` | [pmm.cpp](kernel/mm/pmm.cpp) 用 buddy 管连续物理页，用每 CPU 页缓存（PCP）批量领取和归还小阶块。[slab.cpp](kernel/mm/slab.cpp) 在页上建立固定槽宽的 SLUB 大小类。 | Linux 的 PCP、buddy 与 SLUB 分层。 |
| `kernel/task/` | [scheduler.cpp](kernel/task/scheduler.cpp) 负责抢占、加权调度与唤醒。[process.cpp](kernel/task/process.cpp) 管进程、线程、系统调用、缺页、COW、私有 futex 和任务快照。[elf.cpp](kernel/task/elf.cpp) 负责 ELF 装载。 | 经典 CFS 的 `vruntime`、共享 `mm`、多核 TLB 刷新、`exec` 和 futex。 |
| `kernel/fs/` | [fs.cpp](kernel/fs/fs.cpp) 管 inode、目录、块缓存和 redo 日志。[file.cpp](kernel/fs/file.cpp) 管 fd、共享偏移、管道和控制台。 | xv6 的文件系统和日志，Linux 的文件描述符与打开文件说明。 |
| `kernel/net/` | [wire.cpp](kernel/net/wire.cpp) 管 ARP、IPv4 和校验和，[socket.cpp](kernel/net/socket.cpp) 管 UDP 队列与 fd 接入，[tcp.cpp](kernel/net/tcp.cpp) 管可靠字节流。底层由 [E1000 驱动](am/x86_64/qemu/e1000.cpp) 读写 DMA 描述符。 | 接收队列、邻居解析、TCP 累计确认与重传定时器。 |
| `user/` 与 [abi.h](abi.h) | 用户库、ELF 链接脚本、[shell](user/sh.c) 和独立命令。`abi.h` 定义用户与内核共用的调用号。 | 用户态工具通过系统调用取得内核服务。 |
| `tests/` | 独立启动的内核自测、[用户态自测 ELF](tests/user_smoke.c) 和 shell 自动化。自测与 shell 使用同一个 ELF 装载器。 | 按需运行的验收程序。 |
| `models/` | [缓存和内存序实验](models/README.md)，由宿主编译并运行。 | store buffer、release/acquire、MESI 和伪共享。 |
| `tools/` | 把用户态 ELF 打包成启动时使用的程序归档。 | 构建工具。 |

可以从 `cat note | wc` 入手。Shell 调用 `pipe`、`fork` 和 `dup` 安排文件描述符，再 `exec` 两个 ELF。`cat` 通过 fd 读文件，经过 inode、块缓存和 ATA。`wc` 从另一端读管道，读不到数据时进入等待队列。每次系统调用都经 AM 保存真实寄存器，经内核处理后用 `iretq` 返回。

## 系统范围

### 本地通信与网络实验

在 `os>` 输入 `poll_demo`。父进程同时等两个 socketpair，子进程确认父进程已睡眠后，只向第二个写入一个字节。程序检查第二个 fd 单独就绪，快照中的 `IO_BLOCK` 和 `IO_WAKE` 各增加一。普通 `read/write`、`accept` 和 `poll` 的 I/O 等待都计入这两列；定时睡眠和等待子进程另行记录状态。

教学接口 `poll(fds, count, timeout_ticks)` 最多扫描 16 项，支持读就绪、挂断、错误、无效 fd。0 表示立即返回，负数无限等待，正数使用 BSP 时钟 tick。调用方检查 `revents`，排空缓冲后再处理 EOF。管道、socketpair、串口输入、UDP、TCP 监听和连接 fd 都能参与。在网络 shell 运行 `poll_demo net` 可同时回显 UDP 和一个 TCP 连接，TCP 对端结束写入后程序退出。

默认由 E1000 的 PCI 接收中断触发收包。中断处理屏蔽网卡接收通知，安排软件中断；软件中断每次最多处理四个描述符，批次间释放调度锁，排空后再打开通知。TCP 重传和 ARP 超时始终由时钟推进。这个设计取自 Linux NAPI 的中断与限量轮询机制。用 `iostat` 查看接收中断、批次、空批、帧数和单批最大值。用 `make net-shell smp=4 net_mode=netpoll` 可以切回时钟轮询做对照。[Linux NAPI](https://docs.kernel.org/networking/napi.html)

在普通 shell 输入 `pair_demo`，看父子进程通过 `socketpair` 交换 ping/pong，最后一个对端 fd 关闭后读到 EOF。内核复用两条相反方向的管道队列，`fork` 和 `dup` 共享同一个端点的引用计数。示例见 [pair_demo.c](user/pair_demo.c)。

在 WSL 运行 `make net-shell smp=4` 启动带网卡的系统。在 `os>` 输入 `netecho tcp`，再在第二个 WSL 终端运行下面的客户端。把 guest 命令换成 `netecho udp` 后，可用 `printf quit | nc -u -w1 127.0.0.1 18080` 收回最后一份数据报并结束服务。宿主端口可用 `make net-shell port=18081` 更改。

```python
import socket
with socket.create_connection(("127.0.0.1", 18080)) as client:
    client.sendall(b"hello")
    client.shutdown(socket.SHUT_WR)
    with client.makefile("rb") as stream:
        print(stream.read())  # b'hello'，双方发送 FIN 后读取结束
```

UDP 的反方向可运行 `netecho probe PORT`，它主动解析 QEMU 网关 `10.0.2.2`，向该端口的 WSL 回显程序发出 ping。自动化的 [network.py](tests/network.py) 同时包含宿主的客户端与服务端，仅使用回环端口和临时磁盘。QEMU 用户网络转发宿主连接，抓包记录 guest 与 QEMU 网络后端之间的报文。

**教学范围。** Guest 固定为 IPv4 `10.0.2.15/24`。UDP 支持四个绑定端点，各缓存四份最多 512 字节的数据报；应用用 `sendto/recvfrom` 分别传递载荷和 IPv4 地址。TCP 支持被动打开、一次一个连接、2 KiB 接收窗口，发送端最多保留一个未确认段。超前的数据回复当前 ACK，由发送端补齐缺口。超时按 tick 退避。完整拥塞控制、乱序重组队列、零窗口探测和 TIME-WAIT 回收策略超出这版范围。

`make check-net` 分别用中断和时钟轮询启动，在空闲、单包、突发三种情况下读取同一组计数。两次都在协议入口重放一次入站数据，并在网卡发送前扣下一次出站数据。客户端等待首段由定时器补发，发送超过接收窗口的字节流，半关闭写端并核对回显和 EOF。抓包分别保存到 `build/kernel/echo.pcap` 和 `build/kernel/echo-poll.pcap`。

### 其他内核机制

在 shell 输入 `echo abc >note`，再运行 `cache_demo note`。父子进程分别打开并映射同一文件。两个首次访问各需要一个页表项，内核只填充一个物理页，另一次命中文件页索引。实现在 [fs.cpp](kernel/fs/fs.cpp)。索引用 inode 与文件页号定位页框，只在仍有映射引用时复用；最后一次解除映射就回收页框。写入使涉及的页退出索引，截断使该文件的全部页退出索引。旧映射保留已经装入的版本，后续缺页读取提交后的内容。这一版专用于只读文件映射。

用户程序在 ring 3 运行，可以创建线程、使用虚拟内存、管道与持久化文件系统。WSL 提供编译环境和运行 QEMU 的宿主进程。QEMU 的实现文件集中在 AM 后端目录，内核、用户态、测试都直接放在项目根目录。

启动参数把 QEMU 的 `pc` 机型设为单 socket 和连续 APIC ID，内存设为 128 MiB。内核和示例只使用整数寄存器，暂未保存 FPU/SIMD。调度器使用全局队列，串口输入通过 IRQ4 唤醒读取者，串口输出和 ATA 采用轮询，文件事务由内核锁串行化。教学 ABI 和 shell 命令集有自己的边界，`execve` 当前适用于只剩一个成员的线程组，可同时传入 argv 与 envp。

私有 futex 用地址空间和对齐的 32 位用户地址定位等待者。原始 `futex(FUTEX_WAIT_PRIVATE)` 在值仍等于期望值时睡眠，值变化时返回 `-EAGAIN`。`futex_wake` 返回本次唤醒的线程数。等待区间被解映射时，相关等待返回 `-1`。调用者通过用户态原子操作发布数据。示例见 [futex_demo.c](user/futex_demo.c)，Linux 接口见 [FUTEX_WAIT](https://man7.org/linux/man-pages/man2/FUTEX_WAIT.2const.html)。

用户地址空间分两层管理。[VMA 区间树](kernel/mm/vma.hpp) 按 `[begin, end)` 登记权限、私有或共享、后备文件及偏移。[缺页处理](kernel/task/process.cpp) 根据区间决定是否允许访问，再给具体的 4 KiB 页建立映射。私有匿名区与只读文件区可以远大于实际触碰的页数。匿名共享区在创建时就预留页框，保证 fork 后父子可以在尚未访问的页上共享写入。每个地址空间分别有 256 个 VMA 与 256 条页框记录的额度。区间索引采用固定两层 B+ 树；相邻且属性兼容的区间自动合并，部分 `munmap` 可以裁短或拆开区间。传空地址时从区间树查找空洞；`MAP_FIXED_NOREPLACE` 精确放置，重叠时失败。

只读文件映射通过 `mmap(addr, len, PROT_READ, MAP_PRIVATE, fd, off)` 登记。偏移必须按 4 KiB 对齐，长度向上取整。首次访问才从文件填充物理页并安装只读页表项，末尾零填充，整页在 EOF 之后则触发进程的缺页失败路径。映射持有文件引用，关 fd、删除文件名或 fork 后仍可用。已装入的页没有与后续文件写入或截断联动。用 `munmap` 解除映射。可以从 shell 用 `echo hello >mmap-note` 和 `mmap_demo mmap-note` 验证，输出首字节 `h` 的十进制值 104。示例见 [mmap_demo.c](user/mmap_demo.c)。

`native` 暂未接入。旧项目的 native 后端用 Linux 的信号、`ucontext` 和共享 `mmap` 承载 trap、执行现场和地址映射，这里要接入它需要独立实现这些机制。宿主可直接运行的 `make check-models` 用于缓存和内存序演示。

`make check smp=4` 中包含以下检查。

- PCP 缓存 order 0–2，共享 buddy 处理更高阶申请。实验机固定按 8 张基本页补货，归还达到 32 页时批量回流；其它核缓存的伙伴也会在分配失败前回收并尝试合并。空闲统计包括 PCP。Linux 会按 zone 与负载调节批量和阈值。
- 32–2048 字节的七个槽宽分别维护每核活动 slab 和本地 freelist；槽空闲时用自身空间串链。本核直接归还到活动链，跨核归还进入 slab 的共享链，归属核本地链用尽后再接回。实验版用大小类锁保护共享链，用位图检查重复释放。更大对象走连续页分配。
- 启动自测耗尽可用页后验证 PCP 回流和伙伴合并。各核用屏障检查邻核写入的数据，验证同核与跨核释放后的槽复用顺序，回收后核对空闲页数。
- 忙线程只循环。单核由 LAPIC 抢占它，消费者阻塞后由生产者通过信号量唤醒。多核复用相同的任务状态和队列。
- 用户程序验证多线程 fork 快照、父子私有页隔离、共享页传值、未映射页只终止出错子进程、`kill` 后回收退出状态。最后核对页表、数据页和内核栈全部回收。
- 用户程序从任务快照确认线程进入 futex 等待，检查限量唤醒、跨进程隔离，以及解映射时取消等待。
- `make check-fair` 让权重 1024、2048 的两个繁忙任务竞争同一个 CPU，打印 TSC 计量的两份运行时间。它检查模拟机中的调度行为，时间数值不用于预测物理机性能。
- `make check-journal` 在提交头写盘后停止 QEMU，再启动同一测试盘重放。`make check-shell smp=4` 经过串口接收中断运行 ELF、管道、重定向、`ps`、`futex_demo` 和重启后的文件读取。

对照文档 [Linux 物理内存](https://docs.kernel.org/mm/physical_memory.html) · [经典 CFS](https://docs.kernel.org/scheduler/sched-design-CFS.html) · [EEVDF](https://docs.kernel.org/scheduler/sched-eevdf.html) · [Linux TLB](https://docs.kernel.org/core-api/cachetlb.html) · [xv6 日志实现](https://github.com/mit-pdos/xv6-riscv/blob/riscv/kernel/log.c)
