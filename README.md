<!-- coderabbit-ai-generated:v1 -->

# Disk Cleaner

按单个 YAML 文件管理 Ubuntu 上的日志、Core 文件等数据。只处理已启用的管理目录。**默认模拟；真实删除同时要求 `global.dry_run: false` 和命令行 `--execute`。** 建议先检查 `would_delete` 事件，再启用删除。

## Ubuntu x86_64 / ARM64 原生编译

在 x86_64 主机或 NVIDIA Jetson 的 ARM64 Ubuntu 系统上分别执行以下命令。使用各自架构的原生工具链和库；不需要 CUDA、ROS。要求 C++17（建议 GCC 9+）、CMake 3.16+、yaml-cpp、spdlog 和 GoogleTest（仅测试）。运行时需要可读的 Linux `/proc/self/fdinfo`（含 `mnt_id`）。

```bash
sudo apt update
sudo apt install build-essential cmake libyaml-cpp-dev libspdlog-dev libgtest-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build -j2
(cd build && ctest --output-on-failure)
./build/disk-cleaner --check --config config/config.yaml
```

Jetson 内存紧张时可用 `-j1`。较老的 JetPack 镜像若缺少上述编译器或 CMake 版本，先升级工具链。仅构建程序时可设置 `-DBUILD_TESTING=OFF`。测试使用临时目录和模拟磁盘读数，无需填满系统盘。

## 在临时目录试运行

从源码根目录运行，使用同一个 shell。示例只管理新建的 `logs`，保留一个受保护文件；不引用设备上的示例生产目录。运行账号需要能使用 `/run/lock`。若已运行守护进程，先停止其清理任务。

```bash
demo=$(mktemp -d) || exit 1
mkdir -p "$demo/logs/archive"
printf 'old\n' > "$demo/logs/archive/old.log"
touch -d '8 days ago' "$demo/logs/archive/old.log" "$demo/logs/keep.pid"
cat > "$demo/config.yaml" <<YAML
global:
  dry_run: true
  audit_log: "$demo/audit.jsonl"
retention:
  enabled: true
  max_age_days: 7
  mtime: {enabled: true}
directories:
  - path: "$demo/logs"
    max_size_gb: 1
    target_size_gb: 0.75
    protected:
      patterns: ["*.pid"]
YAML
./build/disk-cleaner --config "$demo/config.yaml" --check
./build/disk-cleaner --config "$demo/config.yaml" --status
./build/disk-cleaner --config "$demo/config.yaml" --once
```

模拟结果中应有 `archive/old.log` 的 `would_delete`，文件仍在。确认后可对这份**临时配置**做一次真实清理：

```bash
sed -i 's/dry_run: true/dry_run: false/' "$demo/config.yaml"
./build/disk-cleaner --config "$demo/config.yaml" --once --execute
ls -la "$demo/logs"
cat "$demo/audit.jsonl"
```

预期删除过期文件及已空的 `archive`，保留 `logs` 和 `keep.pid`。审计日志在管理目录之外。

## 安装与运行

```bash
sudo cmake --install build
sudo install -d -m 0750 /etc/disk-cleaner
# 首次安装时复制模板；升级时保留自己的配置
sudo install -m 0640 /usr/local/share/disk-cleaner/config.yaml /etc/disk-cleaner/config.yaml
sudoedit /etc/disk-cleaner/config.yaml
sudo /usr/local/bin/disk-cleaner --check
sudo /usr/local/bin/disk-cleaner --status
```

默认配置路径是 `/etc/disk-cleaner/config.yaml`。可用 `--config FILE` 指定其他单一配置。先将 [完整模板](config/config.yaml) 中的目录、保护名单、容量、审计路径改为设备实际值，禁用不适用的目录。

| 命令 | 行为 |
| --- | --- |
| `disk-cleaner --check` | 仅加载并校验 YAML；目录存在性和权限需另用状态或模拟运行检查 |
| `disk-cleaner --status` | 只读扫描，输出文件系统空间、目录大小和本轮动态阈值 |
| `disk-cleaner --once` | 模拟一轮，输出并写入 JSONL |
| `disk-cleaner --once --execute` | 真实清理一轮，要求关闭 YAML 模拟开关 |
| `disk-cleaner --daemon` | 前台周期模拟，适合交给 systemd 管理 |
| `disk-cleaner --daemon --execute` | 周期真实清理，要求关闭 YAML 模拟开关 |

`--execute` 与 `dry_run: true` 同时出现时直接报错。无 `--execute` 时即使配置为 `false` 也只能模拟。校验失败、启动失败或单轮发生 I/O 错误时返回非零；候选不足会告警。周期模式启动时读取配置，修改后需重启。按单调时钟调度，跳过已错过的周期，不并发运行；SIGINT / SIGTERM 请求在本轮结束后退出。

### systemd

[服务模板](systemd/disk-cleaner.service) 使用默认安装前缀 `/usr/local`，默认由 root 以模拟模式运行。若改用其他账号，请确保对管理目录有读取、遍历及必要的删除权限，对日志目录和锁文件有相应权限。先完成配置与手工模拟。

```bash
sudo install -m 0644 /usr/local/share/disk-cleaner/disk-cleaner.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now disk-cleaner
sudo journalctl -u disk-cleaner -f
```

启用真实清理：将配置改为 `dry_run: false`，再用 `sudo systemctl edit disk-cleaner` 写入：

```ini
[Service]
ExecStart=
ExecStart=/usr/local/bin/disk-cleaner --daemon --execute --config /etc/disk-cleaner/config.yaml
```

执行 `sudo systemctl restart disk-cleaner`。恢复模拟时去掉覆盖配置中的 `--execute`，设回 `dry_run: true` 并重启。

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:af175fbf2fd20a8f41f7cfe937444462da6b01d5b27f8ad24a3fbc9aed0c7379 -->

<!-- coderabbit-ai-generated-section:v1:25370895dee60aa468eb64043e01733030043b9525b356a7f49da165c258d362 -->

<!-- coderabbit-ai-generated-section:v1:b7bb6807ebf5c989a9a02bb29c676972e9dcd7d8756dc4269e6f7758223aa4a7 -->

<!-- coderabbit-ai-generated-section:v1:81af3c9aec404634bf88d941b626c62b14c969fccccdb84a45b9f761feb2c22d -->

## 规则和计量

每轮按设备号分组，每个文件系统先取一次 `fstatvfs`。总量、空闲量和普通进程可用量分别使用 `f_blocks`、`f_bfree`、`f_bavail` 乘以 `f_frsize`。已用量为总量减空闲量；动态系数和紧急阈值采用 `100 × 可用量 / 总量`。各目录以本轮初始比例匹配 `free_percent_min` 从高到低第一个满足的等级，最大值与目标值都乘该系数，本轮内保持不变。禁用动态容量时系数为 1；启用时须有 0% 等级、系数为正且换算后最大值可表示。

1. **目录容量。** 即使磁盘充足，目录大小严格超过动态最大值时也按 mtime 从旧到新清理到动态目标值，可删除未过期文件。例如磁盘可用 60%、目录 25 GiB、最大 20 GiB、目标 15 GiB，仍需清理约 10 GiB。仅超过目标值不触发。
2. **保留期限。** `retention.enabled` 启用后，时间戳严格早于本轮时间减 `max_age_days × 86400` 秒才过期。mtime 为文件修改时间；文件名正则中的日期和时间捕获组不得重叠，顺序不限。程序从靠前捕获组的起点提取到靠后组的终点，按设备本地时区解析，顺序和中间分隔符必须符合 `format`。例如 `230101_20261213` 对应 `%H%M%S_%Y%m%d`。解析失败只令文件名条件为假。启用的条件按 `AND` 或 `OR` 组合，不能全部关闭。文件名不参与排序。
3. **紧急清理。** 可用比例 ≤ `start_cleanup_percent` 才触发。优先仍超限的目录，其次按 `priority` 从小到大、同值按 YAML 顺序处理，同一目录仍按 mtime 升序。默认只处理已过期文件；仅当 `allow_delete_unexpired: true` 且当前比例 ≤ `critical_free_percent` 时可清理未过期文件。紧急模式每次真实删除前重新读取空间并确认条件，成功删除后再次测量；达到较高的 `target_free_percent` 即停止。
4. **失效符号链接（新增 `broken_symlink`）。** 旧版保留所有链接；升级后，每轮处理完普通文件即检查失效链接，无需新增 YAML 选项，也不受保留期限、目录容量或 `remove_empty_directories` 限制。每个链接消耗一个文件名额，按链接自身的 `st_size`（目标文本字节数）计入删除预算和日志，不计入目录容量或模拟释放量。先用 `--once` 预览，只有 `dry_run: false` 且带 `--execute` 才实际删除。
5. **空目录。** `recursive` 和 `remove_empty_directories` 均开启时，自底向上处理允许删除的空子目录，保留管理根目录。

`max_size_gb`、`target_size_gb` 按 GiB（2³⁰ 字节）计算，可填小数。目录大小累计范围内普通文件的逻辑长度，含受保护文件；每个硬链接路径分别计入。与稀疏文件、硬链接、文件系统保留块相关的实际可用空间变化可能不同。模拟模式以最后一个硬链接文件的分配块数估算释放量，不能保证与真实结果一致。

所有规则共享单轮 `max_files_per_cycle` 与 `max_delete_bytes_per_cycle`（0 表示不限字节）预算。单个文件超过剩余字节预算时跳过，继续检查其余候选；用尽预算则停止本轮文件删除。查看 `warning`、`directory_result`、`disk_result`、`cycle_result` 了解目标、可用空间变化及处理的逻辑字节数。真实清理的 `available_gain_bytes` 取自 `fstatvfs` 的可用空间净增量（减少时记 0），会受到同期其他进程读写的影响。

## 删除与运行边界

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:a339fff441260d25ce0052fe5c49203e9b3e8c44fcd0b0b57d2fc16b6d8d8c11 -->

- 管理根为互不重叠的绝对路径，不允许 `/`、`.`、`..` 或符号链接。不跟随符号链接，不删除 FIFO、Socket、设备文件。
- 只有能确认目标在同一管理根内且不存在时，才删除链接本身。有效链接、跨根路径、需经过其他链接或无法确认的目标（如权限不足）均跳过。链接名或相对路径命中 `protected.files`、`protected.directories` 或 `protected.patterns` 中任一保护规则都会保留。删除前复核链接身份、目标文本和目标是否仍缺失。
- 例如 `localization/2026-12-10/viewer.log` 指向同目录的普通日志。若本轮计划删除该日志，模拟时还会预测链接失效；预算允许时会看到链接的 `would_delete`，目录清空后可看到 `would_remove_directory`。
- `/home/nvidia/.infore/logs` 和 `/home/nvidia/.infore/log` 是两个独立目录，可以在 `directories` 中分别配置。将两项的 `enabled` 和 `recursive` 都设为 `true`，即可按各自的容量和保护规则扫描所有层级。例如 `log/localization/2026-11-19/viewer.log` 由 `log` 管理，不要再把 `log/localization` 单列为管理根。用 `--status` 检查两条 `directory` 记录；子目录计入所属根的总量，不单独显示。
- 递归扫描和空目录清理不设固定层数上限，仍受文件系统、权限和可用资源限制。目录越深或同层待处理子目录越多，可能需要更多时间和内存。扫描出错或重新打开时无法核实目录身份，程序会记录错误并停止本轮对该根的扫描；已完成的删除不会回滚。
- 默认不跨挂载点；`cross_filesystem: true` 允许进入其他设备的子挂载点，仍跳过同设备绑定挂载。跨挂载时若发现目标指向正在遍历的祖先目录，程序会中止该根的扫描并报错。嵌套文件计入该根的容量与期限规则；紧急清理只针对本文件系统。不要用绑定挂载为同一树设置多个管理或审计别名。

<!-- /coderabbit-ai-generated:v1 -->
- `protected.files` 和 `protected.directories` 可填各层同名项或相对于根的确切路径。`protected.patterns` 为 glob，匹配文件和目录；包含 `/` 时匹配相对路径，`*` 不跨 `/`。受保护目录及其内容在所有模式下保留。
- 扫描使用目录描述符。删除前重新验证根和父目录、挂载点、文件类型、设备、inode、大小、mtime 与 ctime，异常时跳过。通过 `/proc/<pid>/fd` 尽力识别正在使用的普通文件；权限、PID 命名空间和并发打开可能导致遗漏。Linux 按名称执行 `unlinkat`，最终检查与删除之间仍可能发生路径替换或目标重建。请将管理根、上级目录和挂载拓扑置于可信控制下，避免同时重命名、替换路径；为活跃日志设置明确保护规则。
- 模拟和真实清理均通过 `flock` 锁定 `/run/lock/disk-cleaner.lock`。锁文件应由 root 或运行账号持有；建议手动运行与服务使用同一账号。切换账号时先停掉所有实例，再由管理员检查已有锁的类型、所有者和权限。不要删除在用锁。
- YAML 配置文件必须放在已启用的管理目录之外，且不能与审计日志或其 `.1` 备份指向同一文件。即使使用相对路径或硬链接，加载配置时也会检查这些日志冲突。
<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:00d98311baedf4bc00ad6f55d5a5bc70b1e49188ee33f796e7192027010259d0 -->

- 审计文件及其 `.1` 备份必须位于管理目录之外的可信位置，为运行账号所有、无符号链接或额外硬链接。模拟与真实清理均写 JSONL，每条一行，约 10 MiB 轮转并保留一份备份。日志无法打开时无法开始清理；配置加载失败见标准错误。

`--once` 和 `--daemon` 都会先写入审计日志，再立即向终端输出同一条 JSON 记录。每条包含文件绝对路径 `path`、大小 `bytes` 和清理规则 `rule`。`deleted` 表示已成功删除，`would_delete` 仅为模拟，`skipped` 表示跳过并附带 `reason`。这些逐文件结果即使在 `global.log_level: off` 时也会输出；周期汇总及诊断仍受该级别控制。通过 systemd 运行时，使用 `journalctl -u disk-cleaner -f -o cat` 查看。

<!-- /coderabbit-ai-generated:v1 -->

<!-- /coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated:v1 -->

<!-- coderabbit-ai-generated-section:v1:ff86bb7080ad50e722c92d98e7977016d15a4bc6dbf2ee67661fefd4b5e7367e -->

## 代码导航

| 源文件 | 职责 |
| --- | --- |
| [config.cpp](src/config.cpp) | 单份 YAML 解析、阈值与路径校验 |
| [filesystem.cpp](src/filesystem.cpp) | 空间读取、递归扫描、保护匹配、失效链接判定、删除验证、空目录、进程锁 |
| [policy.cpp](src/policy.cpp) | 动态容量、文件名时间与过期判断 |
| [engine.cpp](src/engine.cpp) | 文件系统分组、优先级、普通文件与失效链接清理、共享预算；每批保留最旧的 4096 个候选，按游标重扫，模拟记录受单轮文件数限制 |
| [audit.cpp](src/audit.cpp) | JSONL 编码和审计轮转 |
| [main.cpp](src/main.cpp) | 命令行、执行开关、调度、信号和日志 |

<!-- /coderabbit-ai-generated:v1 -->
