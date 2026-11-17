# 多 puzzle 实例：一份代码、两个进程、各用一组配置

同一台 hub 机器上要同时跑多个 puzzle（工作库）时，**不需要复制代码**。hub 的所有
配置都支持 `LANHUB_*` 环境变量覆盖（优先级：环境变量 > 配置文件 > 内置默认值，
见 `backend/app/config.py`），起两个进程、各指各的工作库即可。配置文件本身也可按
实例切换（`--config` 参数 / `LANHUB_CONFIG` 环境变量）。

## 方式 A：一份 config.toml + 环境变量（最省事）

```bash
# 在 backend/ 下
LANHUB_DB=data/71.db LANHUB_PORT=42069 python run.py   # puzzle 71
LANHUB_DB=data/72.db LANHUB_PORT=42070 python run.py   # puzzle 72
```

- 只设两个变量就够了：`LANHUB_DB`（工作库路径）+ `LANHUB_PORT`（端口）。其余配置
  两个实例共用同一份 config.toml（reclaim 超时、client_capability、max_chunks 等）。

## 方式 B：每实例一份 config.toml（`--config` / `LANHUB_CONFIG`）

`run.py` 支持 `--config <path>` 指定配置文件路径（等价于 `LANHUB_CONFIG` 环境变量，
默认 `backend/config.toml`）。每实例一份配置文件，可以**完整独立调整全部参数**
（端口、工作库、reclaim 超时、capability、max_chunks……）。

```bash
# 新建 backend/config.72.toml（其余字段按需）
cat > backend/config.72.toml <<'EOF'
[server]
port = 42070

[database]
path = "data/72.db"
EOF
```

```bash
# 在 backend/ 下
python run.py --config config.72.toml   # puzzle 72（等价 LANHUB_CONFIG=config.72.toml）
python run.py                           # puzzle 71，默认 config.toml
```

- `[database] path` 相对 `backend/` 解析，`data/72.db` 正好指到 `backend/data/72.db`。
- 方式 A、B 可混用：`--config` 指定的文件里仍可用 `LANHUB_*` 覆盖（env 优先级最高）。

## 共同要点

- 一个 venv 可同时被多个进程安全共用（venv 是只读文件，无排他锁），不必每实例重建。
- `python run.py` 的 `BASE_DIR`/`CONFIG_FILE` 都是运行时从 `__file__` 反推的，
  **没有写死绝对路径**，拷贝后的代码换个位置也能跑。

> 注意：`LANHUB_DB` 是**相对 cwd 解析**的（`config.py` 顶部 `LANHUB_DB` 读取处），在 `backend/` 下跑
> `data/72.db` 才指到 `backend/data/72.db`；用绝对路径则与 cwd 无关。

## 各实例天然隔离、互不干扰

| 状态/数据 | 隔离方式 |
|---|---|
| lease / reclaim / small_chunks / chunk_claims | 各写在各自的 .db 文件里 |
| win 记录 | 文件名自带 `{puzzle_number}_{ts}.txt`，同目录不撞 |
| 启动快照 | 各写 `data/backups/{db名}.{ts}.db`，不冲突 |
| 看板 | 每个实例同源托管自己的前端 dist，`http://<ip>:42069` 与 `:42070` 各看各的 |

## Tailscale 场景

`[server] host` 默认 `0.0.0.0`，tailscale IP 就是宿主机上的普通接口地址，**天然
可达，无需 `tailscale serve` / 端口转发**：

- 局域网内用局域网 IP 访问对应端口；
- tailnet 上用 MagicDNS 主机名访问 `http://<机器名>:42070`；
- Rust worker 连第二个 puzzle：`--remote http://<tailscale主机名>:42070`；
- 私有 tailnet 内部互信，无鉴权需求。

## 什么时候才需要「每 puzzle 一目录」的隔离

同机多实例的场景下，目录隔离是**可选项**，只在以下需求出现时才有价值：

- 每个 puzzle 独立的 `data/`（各自备份、win 记录、归档独立）；
- 不同 puzzle pin 不同版本 / 不同机器部署。

做法（在仓库根拷贝代码、各目录用 `--config` 指自己的配置文件）：

```bash
rsync -a --exclude 'backend/data' --exclude 'backend/.venv' ./ puzzle72/
cd puzzle72/backend
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
cp -n /path/to/luckfind/bin/72.db data/72.db
# 改 config.toml 的 [server] port = 42070（或用 LANHUB_PORT 覆盖，不必改文件）
.venv/bin/python run.py
```

**两个不能 `cp -r` 直接带过去的东西：**

1. **`.venv`** —— venv 绑定了解释器绝对路径（`bin/python` shebang、`pyvenv.cfg`），
   复制后即失效；要么重建，要么共用一个 venv。
2. **`data/`** —— 工作库动辄几百 MB 起（chunks 表 8.4M 行），复制是纯浪费；
   每个 puzzle 该用自己那份库（`cp -n` 从 luckfind 新拷）。

**容易漏的坑：前端 dist 的相对路径。** `main.py` 里
`DIST = config.BASE_DIR.parent / "frontend" / "dist"` 是相对 backend/ 上一级解析的。
拷贝时要么保留仓库结构（连 `frontend/` 一起拷，dist 已构建则自动带上），要么在
拷贝里重新 `bun install && bun run build`，否则该实例看板 404。

## 唯一要小心的坑

第二个实例**必须使用不同的工作库**（`LANHUB_DB` 或配置文件里的 `[database] path`）。
不然两个进程会同时打开同一个 .db —— SQLite（WAL）允许双进程写同一文件，结果两个
hub 抢同一个 puzzle 的租约，租约互相 409。

## 何时需要回到「单 hub 多 puzzle」重构

本方案是「每 puzzle 一个进程、看板各看各的」。若某天出现「一个 hub 同时服务多个
puzzle、统一一个看板、API 带 `api/{puzzle_num}/...` 前缀」的需求，才需要引入
多库注册表（config 的 `[[database]]` 数组 / data/ 目录扫描），那是独立的一块工作，
与本方案不冲突、可共存。
