# lan-hub HTTP API 参考

> luckfind remote 模式所连接的 hub（lan-hub，FastAPI）公开的 HTTP API。
> 完整通信时序（worker 侧视角）见 luckfind 仓库的
> `crates/luckfind/docs/remote-protocol.md`。服务端实现：
> `backend/app/`（`routes.py` / `puzzle.py` / `main.py`）。

---

## 1. 概览

| 项 | 值 |
|---|---|
| Base URL | `http://{hub_ip}:42069`（默认端口，可在 hub 侧配置） |
| 路由前缀 | 全部端点挂在 `/api` 下 |
| 请求/响应编码 | JSON（`Content-Type: application/json`） |
| 鉴权 | 工作/管理端点无 per-request token（局域网可信场景）；设备登记 `POST /api/auth` 可被可选 whitelist/blacklist 名单门拒绝（§15/§17）。**已登记 client** 的业务 POST 可走 v2 静态信道信封（transport 层自动解密/加密，§20）；明文匿名昵称轨照旧 |

### 端点一览

| 端点 | 用途 | 分节 |
|---|---|---|
| `GET /api/health` | 存活探针 | §2 |
| `GET /api/status` | puzzle 元信息 + chunk 状态计数 + worker 视图 | §3 |
| `GET /api/coverage` | 覆盖密度统计（只读全表聚合，前端 Home 页分布图） | §23 |
| `GET /api/lookup` | 单 key / 区间状态查询（只读，Home 页查询抽屉）：done / pending / running / reserved / outside | §25 |
| `GET /api/chunks/{id}` | 单 chunk 查询（只读） | §4 |
| `POST /api/chunks/claim` | 领取（可能拆分） | §5 |
| `POST /api/chunks/{id}/heartbeat` | 刷新 lease + 存进度 + 瞬态指标（含 pow proof 进度遥测） | §6 |
| `POST /api/chunks/{id}/done` | 声明扫完（不含命中） | §7 |
| `POST /api/win` | 命中上报（取代 done） | §8 |
| `POST /api/pow` | pow 全窗 digest 提交（Phase 2；pow 默认可用，客户端在 claim 里自选） | §21 |
| `POST /api/chunks/{id}/release` | 保存进度回退 pending | §9 |
| `GET /api/split` | 管理端：后台拆分大块 | §10 |
| `POST /api/prune` | 管理端：后台清理 finished | §11 |
| `POST /api/merge-btcpuzzle-info` | 管理端（admin 凭证）：并入外部 pool 扫过的区间；`range_hex` / start+end / start+count 三形式，`dry_run` 预览（同步） | §18 |
| `POST /api/claim-range` | 客户端登记保留区间（内存） | §19 |
| `POST /api/heartbeat-range` | 保留区间续期 | §19 |
| `POST /api/auth` | 设备登记（明文身份交换） | §15 |
| `GET /api/clients` | 已登记 client 档案 | §16 |
| `POST /api/admin/terminate` | 管理端：**全局终止所有 client**（持久化） | §24.7 |
| `POST /api/admin/resume` | 管理端：解除终止、恢复派活 | §24.8 |

> 本文件按 luckfind 面向协议 + 设备登记分节；hub 其它自有通道（`/api/telemetry`、`/api/devices`
> 机器级遥测；`/api/chunks/{id}/rollback` 管理端回退）不在分节，契约见 `routes.py` 顶部 docstring
> 与 `CLAUDE.md` / `backend/data/README.md`。

### 字段约定

| 约定 | 说明 |
|---|---|
| `worker_id` | 字符串，1–64 字符（Pydantic `min_length=1, max_length=64`）。**双语义**，见下方「worker_id 双语义」；同一 hub 上建议唯一，便于状态页按 worker 分组 |
| `count` | 整数，`1 ≤ count ≤ MAX_CLAIM_COUNT`（默认 1000，`config.py::MAX_CLAIM_COUNT`）。luckfind 恒用 `count=1` |
| hex key | 接受 `^(0x)?[0-9a-fA-F]{1,64}$`：可选 `0x` 前缀、可短、大小写不敏感；短 hex 左补零到 32 字节大端（`bitcoin.py::parse_hex_key`）。**返回**永远是 64 位小写 hex |
| `pubkey` | client Nostr 公钥（auth/clients）：**64-hex（大小写均可）或 `npub1…` bech32**，服务端 `normalize_pubkey` 归一化为小写 64-hex 作 clients 主键（`nostr.py`；非法 → 422） |
| `X-Client-IP` | 可选请求头，覆盖 socket 对端 IP（供单机演示多台 PC 用；局域网可信场景）。默认取 `request.client.host`（`routes.py::_client_ip`） |

#### worker_id 双语义（无验证轨 ↔ auth 轨并存）

同一 hub、同一套端点同时服务两种客户端，靠 `worker_id` 形态隐式区分（判定唯一一处：
`backend/app/clients.py` `resolve_pubkey`——归一化成 pubkey 且 `clients` 表已登记该行，
否则一律匿名；**绝不自动建行**）：

| 轨 | worker_id 形态 | 干活语义 | client 账本（hub.db `clients`） |
|---|---|---|---|
| **匿名昵称轨**（现状，客户端零改动） | 自由文本昵称（如 `pc-1`），或未登记的 hex | 照旧匿名服务，进度仍零验证信任 | **不积累**：无行可积 |
| **auth 轨**（客户端迁移后用） | 该 client 的 **pubkey**（64-hex / `npub`，且已 `POST /api/auth` 登记） | 干活正常派发/心跳/终态化；claim 里带 `"pow": true` 时窗口挂 pow 任务（§21）、收敛走 `/api/pow`；缺省/`false` = 普通 claim | **积累**：claim/done/win/heartbeat 刷 `last_work_at`（活跃）；`total_keys` 默认按 heartbeat 自报 `keys` 弱累计（基线 `last_keys` 落库跨重启）；**该 client 进过 pow 模式（`clients.pow_mode=1`，粘性）后停用弱累计**、`total_keys` 唯一来源 = `/api/pow` 逐窗 `y−x` 的 **verified 口径**（§21.4） |

**客户端怎么进 auth 轨**：先 `POST /api/auth` 登记（§15）——`pubkey` 是身份，`name` 传
旧自由文本 `worker_id`（= 昵称，存 `clients.name` 供 UI）；此后干活端点把 **pubkey 当
`worker_id`** 上报即开始入账。**旧 `worker_id` 字符串不消失**——它语义迁移为昵称
（`clients.name`）。只登记不把 pubkey 当 worker_id 干活 → 仍不入账（身份轨以
"干活 worker_id = 已登记 pubkey"为界）。

`/api/status` worker 行在 worker_id 是已登记 pubkey 时带 `name`（昵称）与 `npub`（该
pubkey 的 NIP-19 编码，**完整值**）供前端显示（`w.name ?? w.worker_id` 兜底）；
匿名昵称轨两个键都没有，UI 显示 worker_id 本身。`npub` 由 `clients.auth_identity`
用**归一化后的** pubkey 重新编码（客户端把 worker_id 写成 `npub`/大写 hex 也得到同一个
规范 npub），前端缩写成 `npub1abcd…wxyz`（`format.abbrNpub`）显示、完整值挂 `title`。
同一次 resolve 还带出**工作量账本** `total_keys`（`clients.total_keys`，落库、跨 hub
重启与跨 puzzle 累积）与 `last_work_at`（最近一次真正干活的时间）——卡片上显示成
「累计 32.1T」芯片（压缩展示，完整数字挂 `title`），与 heartbeat 的瞬态 `keys`
（内存缓存、重启清零）互为补充：前者是账，后者是表。**匿名昵称轨没有这两个键**
（无行可积，见上表），前端据此整块不渲染。
身份/账本相关 UI：`frontend/src/components/Client.vue`。

| 状态码 | 触发 | 响应体 |
|---|---|---|
| **404** | `_require_owner`：chunk 无 lease | `{"detail": "chunk {id} 未被任何 worker 领取"}` |
| **404** | `GET /api/chunks/{id}`：chunk 不存在 | `{"detail": "chunk {id} 不存在"}` |
| **409** | `_require_owner`：chunk 已被其他 worker 领取 | `{"detail": "chunk {id} 已由 {worker_id} 领取"}` |
| **409** | `POST /api/win`：puzzle 已被其他 worker 先标记 solved | `{"detail": "puzzle #{n} 已由其他 worker 标记 solved"}` |
| **403** | `POST /api/auth`：pubkey 被名单门拒绝（§17） | `{"detail": "该 pubkey 不在白名单（whitelist）内"}` / `{"detail": "该 pubkey 在黑名单（blacklist）内"}` |
| **422** | Pydantic 校验失败（缺字段 / 超长 / hex / pubkey 非法等） | `{"detail": [ ... ]}`（FastAPI 默认校验错误结构） |
| **404** | 未知路由 | `{"detail": "not found"}` |

404/409 即 luckfind 端的「lease 已丢」信号（`remote.rs::is_lease_lost`）。404 与 409 的
区分只在文案：**无 lease** vs **被他人持有**，worker 一律按放弃本 chunk 处理。
`/api/win` 的 409「已 solved」同样按放弃处理——worker 下轮 claim 会读到 solved 退出。

---

## 2. GET `/api/health`

存活探针。

```sh
curl http://{hub_ip}:42069/api/health
```

**200**

```json
{ "ok": true }
```

---

## 3. GET `/api/status`

puzzle 元信息 + chunk 状态计数 + 按 `(ip, worker_id)` 分组的 worker 视图。
luckfind 用它做启动连接校验、扫描完成的判定、以及状态行的进度展示。

```sh
curl http://{hub_ip}:42069/api/status
```

**200** — 完整响应结构（`PuzzleService.status` + `routes.py::status`）：

```json
{
  "meta": {
    "puzzle_number": 71,
    "total_bits": 71,
    "chunk_bits_used": 24,
    "total_chunks": 12,
    "completed_chunks": 3,
    "target": "1PWo3JeB9jrGwfHDNpdGK54CRas7fsVzXU",
    "hash160": "739437bb3dd6d1983e66629c5f08c70e52769371",
    "range_start": "0000000000000000000000000000000000000000000000008000000000000000",
    "range_end": "000000000000000000000000000000000000000000000000ffffffffffffffff",
    "next_id": 13,
    "solved": false,
    "win": null
  },
  "summary": {
    "total": 12,
    "pending": 5,
    "running": 4,
    "finished": 3
  },
  "workers": [
    {
      "ip": "192.168.1.20",
      "worker_id": "mac-mini",
      "last_heartbeat": "2026-08-22 03:14:07",
      "chunk_count": 2,
      "chunks": [
        {
          "id": 4,
          "start_hex": "000000000000000000000000000000000000000000000000c000000000000000",
          "current_hex": "000000000000000000000000000000000000000000000000c0aa000000000000",
          "end_hex": "000000000000000000000000000000000000000000000000e000000000000000",
          "claimed_at": "2026-08-22 03:12:01",
          "progress_pct": 66.67,
          "direction": "fwd"
        },
        {
          "id": 5,
          "start_hex": "000000000000000000000000000000000000000000000000e000000000000000",
          "current_hex": "000000000000000000000000000000000000000000000000e000000000000000",
          "end_hex": "0000000000000000000000000000000000000000000000010000000000000000",
          "claimed_at": "2026-08-22 03:12:01",
          "progress_pct": 0.0,
          "direction": "fwd",
          "pow": {
            "task_id": 42,
            "total": 6,
            "done": 3
          }
        }
      ],
      "rate": 1345000.0,
      "keys": 987654321
    }
  ]
}
```

### 字段说明

| 分组 | 字段 | 说明 |
|---|---|---|
| `meta` | `puzzle_number` / `total_bits` | 当前 puzzle 编号与位宽 |
| | `chunk_bits_used` | 拆分使用的低位 bit 数（chunk 空间规模） |
| | `total_chunks` / `completed_chunks` | chunk 总数 / 已完成数 |
| | `target` / `hash160` | 目标地址 / 其 hash160（luckfind 启动时校验一致性） |
| | `solved` | bool——有 worker 命中私钥（win 记录文件存在），未命中 `false` |
| | `win` | `{puzzle_number, worker_id, chunk_id, found_at}` 或 `null`（未命中） |
| | `range_start` / `range_end` | 完整 key 空间（64 位 hex） |
| | `next_id` | 下一个可分配的 chunk id |
| `summary` | `total` / `pending` / `running` / `finished` | 状态计数（`total` = 三者之和） |
| `workers[]` | `ip` / `worker_id` | 分组键 |
| | `name` | **可选**：worker_id 是已登记 pubkey 时 = 该 client 昵称（auth `name`，见 §1 worker_id 双语义）；匿名昵称轨缺省 → 前端兜底显示 `worker_id` |
| | `npub` | **可选**：同上条件 = 该 pubkey 的 NIP-19 bech32（`npub1…`，**完整值**，由归一化 pubkey 编码）；前端缩写成 `npub1abcd…wxyz` 显示在卡片上（完整值 `title`）。匿名昵称轨 / 旧 hub 无此键 |
| | `total_keys` | **可选**：同上条件 = 该 client 的**累计工作量**（hub.db `clients.total_keys`，落库、**跨 hub 重启与跨 puzzle 存活**；默认按心跳自报 `keys` 弱累计；该 client 进过 pow 模式后改为 verified 口径，见 §1/§21.4）。前端压缩显示成「累计 32.1T」（完整数字挂 `title`，`format.fmtCompact`）。匿名昵称轨无此键 |
| | `last_work_at` | **可选**：同上条件 = 最近一次真正干活的时间（`clients.last_work_at`，claim/heartbeat/done/win//api/pow 刷新，auth 不碰）；登记了但没干过活为 `null`。匿名昵称轨无此键 |
| | `last_heartbeat` | 该 worker 名下所有 chunk 中最新心跳时间（`YYYY-MM-DD HH:MM:SS`） |
| | `chunk_count` / `chunks[]` | 名下 lease 数 / 明细 |
| | `rate` / `keys` | **瞬态指标**（内存缓存，重启清零，未上报则为 `null`）——与本行的 `total_keys` 不同：那是落库的账，这里只反映客户端当前进程 |
| | `telemetry` / `online` | **可选**（该设备上报过 `POST /api/telemetry` 才有）：hub.db 里最近一条机器级遥测快照（`{cpu?, gpu?, mem?, up_s?}`）与在线标记（按 `[telemetry] offline_seconds` 判定，与 chunk lease 存活性解耦）。纯增量字段，见 `docs/client-auth.md` 遥测一节 |
| `chunks[]` | `start_hex` / `current_hex` / `end_hex` | 领取起点 / 当前进度 / 上界 |
| | `claimed_at` | 领取时间 |
| | `progress_pct` | `(current-start)/(end-start)×100`，两位小数；宽度为 0 时为 0。**pow 窗口恒为 0**（hub 冻结 current/end），前端改看下面的 `pow` |
| | `direction` | `"fwd"` / `"rev"`——**瞬态缓存**（`routes.py::status` 内，由 `direction.py` 维护），由最近一次进度字段推断，重启/未上报默认 `"fwd"` |
| | `pow` | **可选**：该 chunk 有 active pow 任务（§21）时存在，`{task_id, total, done}`——`total` = 任务公布的 proof 个数（`proof_hash160s` 长度），`done` = 客户端心跳自报的命中数（`metrics` 内存缓存，**不可验证、不参与记账**；收敛仍只由 `/api/pow` 的 digest 决定）。旧 hub / 非 pow chunk 无此键 |

响应顶层另含 **`ranges[]`**：当前**活动**保留区间（`claim-range`/`heartbeat-range` 预留，
**纯内存**，见 §19）。该字段只读展示，luckfind 客户端可忽略；空（无活动保留）时为空数组。

顶层另含 **`split_running` / `last_split` / `prune_running` / `last_prune`**：管理端后台
拆分/清理任务的运行状态与最近一次结果（HTTP 端点立刻返回 `accepted`，进度经这里广播；
语义见 §10/§11）。同为纯增量键，客户端可忽略。

顶层另含 **`pow_enabled: bool`**（Phase 2：hub 的 pow **可用性**，默认 `true`，见 §21）。
它只表示 hub 没有紧急关闭 pow；**是否真的走 pow 由客户端自己决定**——想进 pow 就在
claim 里带 `"pow": true`（且自身是已登记 auth 轨 client），否则按普通 claim 走。纯增量键，
旧客户端/旧前端忽略即可。

顶层另含 **`vault: string`**：命中扫币的收款地址（hub 配置 `[btc] vault` 的只读快照，见 §22）。
非空即该功能已开启（命中后奖金全额转入该地址），留空 = 未配置、功能整体短路。**是收款地址、
不是私钥**（私钥永不进 status，见 §22.7），仅供仪表盘在页脚展示 + 链到 mempool，客户端忽略即可。

顶层另含 **全局终止**字段（管理页 `/admin` 的「终止所有 client」，见 §24.7/§24.8）：

```json
{
  "terminated": true,
  "code": "TERMINATED",
  "termination": {
    "version": 1,
    "code": "TERMINATED",
    "puzzle_number": 71,
    "at": "2026-10-26T12:34:56Z",
    "reason": "btcpuzzle 已解出、资产已转走",
    "actor_ip": "192.168.1.5"
  }
}
```

未终止时 `terminated: false`、`code: null`、`termination: null`。**HTTP 仍是 200**——
网关/仪表盘靠这个字段展示横幅，旧客户端把它当普通状态忽略。终止与 `meta.solved` **分开**：
外部平台解出私钥时本地 `meta.solved` 仍是 `false`，但 `terminated` 为真。状态文件
`data/terminated.json` 持久化 ⇒ hub 重启后仍然生效。

> 注意 `summary.pending + summary.running == 0` 是 luckfind worker 判定「全部扫完」的
> 退出条件（`remote.rs::run` 的 `summary.pending + summary.running == 0`），即它只看这两个计数，不看 `finished`。此外
> `meta.solved == true`、claim/heartbeat 响应的 `solved == true`、或（新客户端看）
> `terminated == true` 会**立即**让 worker 停止（别的 worker 命中 / 管理员远程终止；
> `remote.rs` 三处停止点：启动 `connect`、claim 后、心跳响应）。

---

## 4. GET `/api/chunks/{id}`

查询**单个 chunk** 的当前信息与状态（只读，管理/排障用；任何调用方可见，不做归属校验）。

```sh
curl http://{hub_ip}:42069/api/chunks/4
```

**响应**（`200 OK`）

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | int | chunk 区间 id |
| `current_hex` | string | 当前覆盖区间起点（64 位小写 hex；`finished` 时 `== end_hex`） |
| `end_hex` | string | 覆盖区间独占上界（64 位小写 hex） |
| `status` | string | `"pending"` / `"running"` / `"finished"`（与 `/api/status` 的 `summary` 计数同语义） |
| `worker` | object? | **仅 `running` 且带 lease 时存在**（见下） |
| `direction` | string? | **仅 `running` 时存在**：`"fwd"` / `"rev"`——瞬态缓存（`direction.py`），由最近一次进度字段推断，未上报默认 `"fwd"` |

`worker`（running 且带 lease 时）：

| 字段 | 类型 | 说明 |
|---|---|---|
| `worker_id` / `worker_ip` | string | 领取者标识 / 来源 IP |
| `start_hex` | string | 本次领取起点（64 位小写 hex） |
| `claimed_at` / `heartbeat_at` | string | 领取时间 / 最近心跳（`YYYY-MM-DD HH:MM:SS`） |
| `progress_pct` | number | `(current-start)/(end-start)×100`，两位小数；宽度为 0 时为 0 |

**示例**

```json
{
  "id": 4,
  "current_hex": "000000000000000000000000000000000000000000000000c0aa000000000000",
  "end_hex": "000000000000000000000000000000000000000000000000e000000000000000",
  "status": "running",
  "worker": {
    "worker_id": "pc-1",
    "worker_ip": "192.168.1.10",
    "start_hex": "000000000000000000000000000000000000000000000000c000000000000000",
    "claimed_at": "2026-08-22 03:12:01",
    "heartbeat_at": "2026-08-22 03:12:31",
    "progress_pct": 66.67
  },
  "direction": "fwd"
}
```

**错误**

| 状态码 | 触发 | 响应体 |
|---|---|---|
| **404** | chunk 不存在 | `{"detail": "chunk {id} 不存在"}` |

---

## 5. POST `/api/chunks/claim`

领取（原子地）`count` 个 pending chunk：置 `running` + 写 lease。**优先分配小区间**
（客户端声明 `capability` 优先，未传/0 取配置 `client_capability`，出厂 2^41）；
宽度超客户端实际 capability 的 chunk 才拆分——普通块按能力值边界切成恰为该
capability 宽的右片，超大块（≥ `base_width_random`）在随机位置切出 capability 等宽
的窗口、两侧各留 pending 翼（见下方「领取语义」第 4 条）。

```sh
curl -X POST http://{hub_ip}:42069/api/chunks/claim \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "mac-mini", "count": 1, "capability": 2199023255552}'
```

**请求体**

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `worker_id` | string | ✓ | 1–64 字符 |
| `count` | int | ✓ | 1 ≤ count ≤ 1000 |
| `capability` | int | ✗ | ≥0；声明客户端处理多少个 keys 后再 reclaim。0 或缺省 = 配置 `client_capability`（默认 2^41，可调）；大于 2^41 按 2^41 处理 |
| `pow` | bool | ✗ | 缺省 `false` = 普通 claim（done 直过）；`true` = 客户端自选 pow 模式：本次交出的每个窗口附带 `task`，收敛走 `POST /api/pow`。要求 `worker_id` 是**已登记 pubkey**（否则 400）；hub 紧急总闸关（`pow_enabled=false`）时**静默退化**为无 task 的普通 claim |

**200**

```json
{
  "granted": 1,
  "chunks": [
    { "id": 4, "current_hex": "0000...c0aa...", "end_hex": "0000...e000..." }
  ],
  "solved": false
}
```

`granted` = 实际领取数（≤ `count`）。`granted == 0` 且 `chunks` 为空 = 当前没有可领的
pending chunk（要么全在别处跑，要么已扫完）。`solved == true` 表示 puzzle 已被别的
worker 命中——luckfind 读到即**停止工作**（`remote.rs` claim 后检查）。

**全局终止（管理页「终止所有 client」，§24.7）生效时**，claim 立即回停止响应
（HTTP **200**——老客户端不把 4xx 当停止信号）：

```json
{
  "granted": 0,
  "chunks": [],
  "solved": true,
  "terminated": true,
  "code": "TERMINATED",
  "termination": {
    "version": 1, "code": "TERMINATED", "puzzle_number": 71,
    "at": "2026-10-26T03:12:00Z", "reason": "btcpuzzle 已解出，资产已转走",
    "actor_ip": "192.168.1.9"
  },
  "detail": "管理员已远程终止所有 client 的运行；终止时间 …；原因：…。请停止扫描（恢复需管理员在 /admin 解除终止）。"
}
```

`solved: true` 在这里是**兼容字段**：旧 Rust client 只认它，靠它停下；`terminated` /
`code` 让新客户端区分「真命中」与「管理员终止」。**`/api/status` 的 `meta.solved`
仍是 false**（终止 ≠ solved），所以不会误报命中、不触发命中铃声。恢复运行只需管理
页点「恢复运行」（§24.8），下一次 claim 即恢复派活，无需重启 hub。

> **pow 任务挂载（Phase 2；pow 默认可用，客户端自选）**：本次 claim 带 `"pow": true`
> 且 `worker_id` 是**已登记 pubkey**（§1 auth 轨）时，每个交出的窗口会附带一个 pow
> 任务——`chunks[]` 项里多一把 `task` 键（见 §21.1）。**不带 `task`** 的 granted 项 =
> 无 pow 语义（没带 `pow` / 匿名昵称轨 / 窗口过窄 / 紧急总闸关），客户端按老流程直接
> done/release 即可。**旧客户端不传 `pow` 就永不被挂任务**——默认值刻意是 `false`。

### 领取语义（`puzzle.py`，`PuzzleService.claim`）

两道能力值闸 + 随机回退，依次放行：

1. **① 客户端声明能力值**：从 `small_chunks` 注册表按宽度加权挑一个宽度 ≤
   `min(capability, 2^41)` 的 pending chunk（取整表 `width` 做累积和抽点——池内
   按行随机 = 短块过权，故与 ③ 一样按 keyspace 加权；陈旧/保留行移出后重抽）。
   未传/0 跳过此闸。注册表由 hub 维护（启动全量重建 +
   各写库点增量 `sync_small_chunk`，见 `db.py`）。
2. **② 配置默认能力值**：声明者探不到（声明值小于池最小宽度）时，改挑宽度 ≤
   `min(client_capability, 2^41)` 的 pending chunk——默认值作第二道闸，声明者也能
   领到 ≤ 默认的更宽块。声明值 ≥ 默认值时上一闸已覆盖，跳过此查。
3. **③ 回退随机**：两闸都探不到或注册表真空（无任何 pending 小区间）才回退
   pending——`_pick_random_pending` **按 keyspace（end−current）加权**：在
   `[range_start, range_end)` 均匀取随机点 `r`，用 `current ≤ r < end` 找包含它的
   pending chunk（`idx_chunks_pending_current` 部分索引倒序取前驱，在 Python 里
   挑第一个 `end>r` 的覆盖行；`end>r` **不**写进 SQL——写上后 `LIMIT 8` 为凑满 8 行
   会把整段索引扫完，20ms/次；不写则第一行即命中。正常库第一行即命中；覆盖行被
   保留/重叠时继续翻页看下一个覆盖行，每页 8 行、最多 512 行——只防病态库）；`r` 落在已扫/在扫空洞或活动保留
   区间 → 重新抽 `r`。正常派发路径上每个待扫 key 的选中概率相同（不再按行等概率
   而过权短块）。索引只在启动时建/校验一次，查找 ~17µs/次 @ 20 万行。**64 次重抽不中（谜题
   接近扫完、大面积保留区间）或 meta 区间缺失/退化时退回 `_pick_row_uniform`
   按行均匀兜底**——保证有 pending 行就派得出，但兜底路径会过权短块；2^70 的
   区间里当前已扫只有 2^48.8 量级，正常库几乎一次命中，走不到这里。
   历史：按 id 空间取随机起点（每块概率 ∝ 它前面那段 id 空洞的大小）在 prune 掏空
   id 后**成团**（2026-10-01 生产库实测约 53% 的 claim 全塌到同一段带里、按 id 序
   逐格 +1 推进，前端表现为一台 PC 卡片上连号的一串 0.0% 新窗口）并**饿死大头**
   （id ≥ 16876943 那片稠密区持有 83.7% 的 pending 行、70.3% 的剩余 keyspace，旧
   实现只把 1.6% 的 claim 派过去）。2026-10-01–2026-10-22 的「按行均匀」修掉了成
   团，但按行等概率 ⇒ 短块里的 key 比长块里的更常被选中；现改为按宽度加权。
   注：池里最窄的死区兜底 `_pick_smallest_pending` 暂时禁用（领取链里已注释），
   需要时取消注释加回。
4. **拆分**：只有**宽度 > 客户端实际 capability**（声明值，未声明取配置默认
   `client_capability`）且 `total_chunks < MAX_CHUNKS` 才拆分——客户端一个扫描周期
   能扫完的块不拆、整体交出。切点按块宽分档：
   - **普通块**（宽度 < 配置键 `reclaim.base_width_random`，默认 2^41）：拆分点固定为
     `d = end − 客户端实际 capability`——`[cur, d)` 落库为新的 pending chunk
     （id = `next_id`，窄则入小池），把恰为该 capability 宽的 `[d, end)` 交给
     worker（一个扫描周期内扫完）。
   - **超大块**（宽度 ≥ `reclaim.base_width_random`）：在**随机位置**切出恰为该
     capability 宽的窗口 `[lo, hi)` 交给 worker——保留原 chunk id 的 running 切片，
     并把窗口两侧各留成独立 pending 翼 `[cur, lo)` / `[hi, end)`。余量 `spare =
     end − cur − capability ≥ 2` 时内切出**双翼**（让巨型 chunk 的剩余尽快碎片化、
     可被多台 worker 并行领取），`spare == 1` 或接近 `MAX_CHUNKS` 时贴边只留单翼。
     返回的 `end_hex` = 窗口顶 `hi`（**不是整块 end**）：worker 只扫 `[lo, hi)`，
     右段由右翼 pending 行承接。
   **宽度 ≤ 客户端实际 capability 的 chunk 不拆分，整体交出、直接扫完**——不再随机
   点切出 ≫ capability 的整段右片让 worker 慢慢磨。
5. 事务内：原 chunk 置 `running`，写入 `worker_leases`（`claimed_at = heartbeat_at = now`）。

**因此 `current_hex` 不一定是 chunk 的原始起点**——宽 chunk 被切过后，交给你的是一个
**恰为你的 capability 宽、一次扫描周期能扫完**的连续切片（普通块取 end 侧、超大块取
随机位置）。每个 worker 拿到的扫描区间是**独占**的，无重叠（切片 `[lo, hi)` 与左右翼
把原 chunk 覆盖完整）。客户端能力值语义：声明"我扫大约这么多 keys 就会 reclaim"，hub
据此优先发宽度匹配的小区间、并按同一宽度拆普通块/切超大块窗口，旧客户端不传该字段，
行为即默认 `client_capability`（配置可调，出厂 2^41）。

---

## 6. POST `/api/chunks/{id}/heartbeat`

刷新 lease 存活 + 可选保存扫描进度 + 上报瞬态速率指标。luckfind 每 30s 调用一次。

```sh
curl -X POST http://{hub_ip}:42069/api/chunks/4/heartbeat \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "mac-mini", "current_hex": "0000...c0aa...", "keys": 987654321, "rate": 1345000.0}'
```

**请求体**（`ChunkUpdate`，`routes.py::ChunkUpdate`）

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `worker_id` | string | ✓ | 必须与 lease 持有者一致，否则 404/409 |
| `current_hex` | string? | — | **正向**扫描的下一个待扫 key（hex，规则见 §1） |
| `end_hex` | string? | — | **反向**扫描收缩后的独占上界（`sk + 1`）；正向留空 |
| `keys` | int? | — | worker 进程累计扫描 key 数（瞬态，≥0） |
| `rate` | float? | — | 扫描速率 keys/s（瞬态，≥0） |
| `proofs_done` | int? | — | **pow 窗口**自报已命中的 proof 个数（≥0）。UI 进度：hub 只按 `chunk_id` 缓存，随 `/api/status` 的 `chunks[].pow.done` 回显；**不可验证、不参与记账**（收敛看 §21 的 `/api/pow`）。旧客户端不带、旧 hub 忽略 |

> **pow 窗口的 proof 进度心跳**：客户端每命中一个 proof 就立即发一次本端点，body 形如
> `{"worker_id": "<pubkey>", "keys": 987654321, "rate": 1345000.0, "proofs_done": 3}`
> ——不带 `current_hex`/`end_hex`（pow 窗口本来也不落位置）。它同时起到续租作用
> （两个 proof 在窗口里可能隔得很远）。进度只进内存：`metrics.update_proofs` 按
> `chunk_id` 缓存（只增不减；重领时 claim 清掉上一轮值），`/api/status` 展示时截到
> `total` 并 prune 已离场的 chunk。**不产生 partial credit**——窗口能否完成仍只由
> §21.3 的全窗 digest 决定。

**200**

```json
{ "ok": true, "solved": false }
```

`solved == true` 表示 puzzle 已被别的 worker 命中——正在扫 chunk 的 worker 读到后
**提前放弃本 claim**（`remote.rs` 心跳闭包：置 abort，下轮 claim 退出）。

**全局终止生效时**（§24.7）心跳同样回停止响应，HTTP **200**：

```json
{
  "ok": true,
  "solved": true,
  "terminated": true,
  "code": "TERMINATED",
  "termination": { …同 §5 的 termination 记录… },
  "detail": "管理员已远程终止所有 client …"
}
```

与 claim 一样，`solved: true` 是给旧客户端的兼容停止信号，`terminated`/`code` 供新
客户端区分；`meta.solved` 不变。心跳在**校验归属之前**就短路——即使 lease 已被回收，
在跑的 client 也能收到停止信号（不用等 claim 轮次）。

### 副作用（`PuzzleService.heartbeat` + `routes.py::heartbeat`）

| 动作 | 位置 | 说明 |
|---|---|---|
| 校验归属 | SQLite | `_require_owner`：无 lease → 404，他人持有 → 409 |
| 保存进度 | SQLite | `current_hex`/`end_hex` 任一非空即 `UPDATE chunks` 对应列；**pow：该 chunk 有 active task 时跳过**（见下注，只续租不挪窗） |
| 刷新 lease | SQLite | `UPDATE worker_leases SET heartbeat_at = now`（这是回收判据） |
| 速率指标 | **内存** | `metrics.update`：`rate`/`keys` 按 `(ip, worker_id)` 缓存，不落库 |
| proof 进度 | **内存** | `metrics.update_proofs`：`proofs_done` 按 `chunk_id` 缓存，只给 `/api/status` 的 `chunks[].pow.done` 显示；**不授信、不记账**。重领时 claim 清掉上一轮值，status 顺带清理已离场的 chunk |
| 方向推断 | **内存** | `direction.update`：带 `current` → `"fwd"`，带 `end` → `"rev"` |

> `current_hex` / `end_hex` 均为可选，旧客户端不传任何进度字段也完全合法——hub 仍会
> 刷新 lease（`remote.rs::ChunkUpdateBody` 即通过 `skip_serializing_if`
> 只发非空字段）。
>
> **pow（Phase 2）**：有 active pow 任务（§21）的 chunk 其窗口**冻结在认领快照**——自报
> `current_hex`/`end_hex` 移动会跳过 proof 位置、破坏全窗 digest 的验证前提，故 hub
> **忽略进度字段、只刷 `heartbeat_at` 续租**（窗口不因心跳而挪，收敛只能走 §21
> `POST /api/pow`）。无 active task 的 chunk（没带 pow / 总闸关 / 窄窗）照旧保存进度。

---

## 7. POST `/api/chunks/{id}/done`

声明 chunk 已扫完（**不含命中**——命中改走 §8 `/api/win`）。luckfind 在整段扫完时调用。

```sh
curl -X POST http://{hub_ip}:42069/api/chunks/4/done \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "mac-mini"}'
```

**请求体**：至少 `{"worker_id"}`。路由复用 `ChunkUpdate` 模型，`current_hex`/`end_hex`/
`keys`/`rate` 传了也会被忽略。

**200**

```json
{ "ok": true }
```

### 副作用（`PuzzleService.done` + `routes.py::done`）

- 校验归属（404/409，同 heartbeat）。
- `chunks.status = finished`，`current = end`。
- `meta.completed_chunks += 1`。
- **删除 lease**（`DELETE FROM worker_leases`）。
- 清方向缓存（`direction.remove`）。

> done 之后 lease 已删，worker 再对这个 id 发 heartbeat/release 会拿到 **404**。
>
> **pow（Phase 2）**：该 chunk 有 active pow 任务（§21）时，done 直接 **409**（自报
> "扫完"不授信——可跳段、把没算过的 keys 记成 finished），须 `POST /api/pow` 提交全窗
> digest 证明真扫过。无 active task 的 chunk（没带 pow / 总闸关 / 窄窗）照旧直过。

---

## 8. POST `/api/win`

**命中上报**（取代 done）：worker 找到私钥时调用。hub 最终化命中 chunk（同 done）+
落 win 记录文件 + 置 puzzle solved。命中的 worker 总会在本地留一份 `aman_*.txt`；
请求可选带 `private_key`，非空时 hub 在 data/ 另存一份 key 文件（不落库、不进 status
回显）。**带不带**取决于客户端：WebX 前端恒带；Rust luckfind 只在 **auth 轨**（body 被
v2 信封密封）带，匿名昵称轨的 body 是明文 HTTP → 不带（见 §22.7）。

`chunk_id` 现为**可选**：hub 自有 worker 命中给 `chunk_id`（校验 lease 归属）；**外部
命中**（如 btcpuzzle.info worker 扫到 target、从未领过 hub chunk）省略 `chunk_id`、
带 `private_key`——hub 按私钥反查它落在哪个 chunk 的 `[current, end)` 内，自动取
chunk_id 并终态化、删该 chunk 的 lease（正在扫的本地 worker 下轮心跳 404 自行停手）。

```sh
# 内部命中：给 chunk_id
curl -X POST http://{hub_ip}:42069/api/win \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "mac-mini", "chunk_id": 4}'

# 外部命中（bpi）：只给 private_key，hub 自动定位 chunk
curl -X POST http://{hub_ip}:42069/api/win \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "btcpuzzle-worker", "private_key": "0000...c0aa..."}'
```

**请求体**（`WinRequest`，`routes.py`）

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `worker_id` | string | ✓ | 1–64 字符。内部命中须与 chunk 的 lease 持有者一致（否则 404/409）；外部命中为自由标签 |
| `chunk_id` | int? | 内部命中✓ | 命中的 chunk 区间 id（≥1）；外部命中省略（此时必须带 `private_key`） |
| `private_key` | string? | 外部命中✓ | 命中私钥（≤256 字符）：非空时 hub 在 data/ 另存 `{puzzle_number}_{timestamp}_key.txt`，并作为外部路径定位 chunk 的依据 |

**200**

```json
{ "ok": true, "solved": true, "puzzle_number": 71 }
```

`puzzle_number` = 本次命中的 puzzle 号（响应发生时从工作库读到的值）。**400**：外部命中
（未给 `chunk_id`）却没带 `private_key`。

**409**：puzzle 已被其他 worker 先标记 solved（并发命中也只有第一个赢）——
响应体 `{"detail": "puzzle #{n} 已由其他 worker 标记 solved"}`。

> **失败路径的私钥恢复**：409（已被抢先 solved / chunk 归了别人）与 404（该 chunk
> 已无 lease）**若请求带了 `private_key`，照样落 key 文件**（watchdog 自然接手扫币），
> 见下面「副作用」末段——赢家可能在匿名昵称轨、压根没带私钥，输家手里那把反而是全场
> 唯一一份。响应状态码不变。

### 副作用（`puzzle.py` `PuzzleService.win` + `routes.py`）

内部路径（给了 `chunk_id`）：
1. 校验归属（404/409，同 done）。
2. `chunks.status = finished`、`current = end`、`meta.completed_chunks += 1`、删 lease
   （与 done 完全一致——命中 chunk 是 genuine 扫描结果，照常终态化）。
3. 原子写 win 记录文件 `backend/data/{puzzle_number}_{YYYYmmdd_HHMMSS}.txt`
   （`O_CREAT|O_EXCL`，第一个写成功者赢得 solved；内容含 `worker_id`/`chunk_id`/
   `found_at`，文件随 data/ 一起被 gitignore）。
4. **若请求带 `private_key`（非空）**：另存
   `backend/data/{puzzle_number}_{YYYYmmdd_HHMMSS}_key.txt`（同样 O_EXCL 原子写、
   权限 `0600`）。key 文件**独立于 win 记录**——记录文件会被 status 解析回显，私钥
   绝不进 `/api/status`（`win.py` 的 `_win_files()` 显式过滤 `*_key.txt`）。
5. 文件存在即 `solved`：状态页 `meta.solved=true`、`meta.win` 带命中详情；
   claim/heartbeat 响应 `solved=true`，其它 worker 据此停止。

> **pow（Phase 2）**：命中终态化该 chunk 时，其 active pow 任务一并作废（§21.2 取消点）。
> win 优先级最高——真命中直接终态化 puzzle，不因窗口上有 pow 任务而卡住。

**`/api/win` 返回后的后续动作**（`routes.py` 的 `/api/win`，`PuzzleService.win` 返回之后
的唯一收敛点——被抢占的调用早已 409 退出，所以重启 / 心跳 / status 轮询不会重放）：

6. **Mac 值守提醒**（`alerts.puzzle_solved`）：后台线程弹系统通知 + 循环播提示音
   （`[alert]`，仅 macOS，非 macOS 降级 no-op）。只在**首次真正 solved** 时触发一次。

7. **命中扫币由 watchdog 接手，不在 hub 里跑**（§22）：上面第 4 步落的
   `{puzzle}_{stamp}_key.txt` 是唯一触发条件——`watchdog.py` 每秒扫 `data/`，约 1s 内
   用命中私钥派生 Legacy(P2PKH) 地址、校验它 == `meta.target`，把该地址的主网余额全额
   转给 `[btc] vault`。hub 只负责**落 key 文件**，不广播、不写扫币记录；因此 hub 重启
   不会切断已开始的扫币（这正是 2026-09-28 把它从 hub 线程搬出去的理由）。`[btc] vault`
   未配时 watchdog 不扫，`/api/win` 行为不受影响。

> **钱没搬走会再响一次铃**（`alerts.sweep_not_moved`，`sweep.ALERT_STATUSES`）：第 6 步
> 那声铃只说明"解出来了"，奖金有没有到手是另一回事。扫币落到 `below-min` / `inputs-spent`
> / `error` / `key-mismatch` / `bad-vault` / `dust` / `no-funds` 时，用**不同音色**
> （Basso，不是报喜的 Glass）**抢占**上一段还没响完的铃声——两段音色相同地叠在一起，
> 半夜根本分不出"钱在搬"还是"钱没搬"。`no-key` 刻意不在其列（匿名昵称轨每次命中都这样，
> 属预期且没有钥可扫）。

外部路径（省略 `chunk_id`）：
1. `private_key` 非空（否则 400）→ 按 32 字节大端键反查：`chunks` 中
   `current <= key < end AND status <> finished` 的那个 chunk = 命中 chunk。
2. **先**原子抢占 solved（`win.record` O_EXCL）；失败（已被先命中）→ 409，**不碰**
   任何 chunk。
3. 抢占成功 → 终态化命中 chunk（守卫式 `UPDATE … AND status <> finished`，仅实际
   变更才 `completed_chunks+1`）+ 删其 lease（本地 worker 下轮心跳 404 放弃）。定位
   不到（该段 chunk 已被 merge/delete 处理完）→ 只落 win 记录、不改任何 chunk——
   solved 照样让所有 claim/heartbeat 停手。

> 若记录文件已存在（已被别的 worker 先命中）：内部路径的 chunk 已在第 2 步终态化
> （无害，客户端把 409 当 lease 丢失）；外部路径因先抢占而不改动任何 chunk。
> key 文件写入位于记录文件之后，且不参与 solved 判定：仅记录文件的存在是 solved 标记。

**失败路径的私钥恢复**（`routes.py` 的 `/api/win` except 分支，2026-09-13）：

`PuzzleService.win` 抛 `LeaseError`（409 已被抢先 solved / chunk 归了别人，或 404 该
chunk 已无 lease）时，**只要请求带了 `private_key`**，hub 仍走一遍：

1. `win.record_key()` 落 `{puzzle_number}_{stamp}_key.txt`（O_EXCL、0600、**幂等**：
   一个 puzzle 至多一份，第一个赢）。**返回了路径 = 本次调用创建了它**。
2. 落盘即完事：watchdog 盯着 `data/`，约 1s 内接手扫币（§22）。hub 在这里**不**广播、
   不写扫币记录——只要文件存在，无论是成功 win 还是 409/404 的补落，触发条件都相同。

为什么：`win.record` 在写记录前就返回 None 了，key 文件的写入在它后面 ⇒ 修前这些路径
**一个字节都不落**。而输家手里那把私钥可能是全场唯一一份——赢家在匿名昵称轨时根本不带
（§22.7），此时 hub 会一把私钥都没有：自动扫币不触发、只能退出到 CLI 手工补扫，而窗口期
直接决定钱是否到手（§22 开头）。`_require_owner` 的 404 在 reclaim 竞态下比 409 还常见
（lease 被回收、新 worker 还没认领），所以这一支一并覆盖。

私钥真伪与"谁先谁后"无关：sweep 的闸 1（派生地址必须 == `meta.target`）照旧兜底，伪造
私钥只会留下一条 `key-mismatch` 记录；"仅当本次创建了文件"则天然限流——同一把（或伪造
的）私钥重复上报时文件已存在，不会反复起扫币线程。补落失败（磁盘满等）只记日志，
**状态码原样保留**（409/404 语义是客户端判"lease 丢了"的依据，不能被盖成 500）。
不响铃——值守提醒是真正 solved 那一次的事。

> **同目录三种文件按名字形状分家，扫币记录不是 solved 标记**：命中记录
> `{puzzle}_{stamp}.txt`、命中私钥 `{puzzle}_{stamp}_key.txt`、扫币记录
> `{puzzle}_{stamp}[_n]_sweep.txt` 都住 `data/`，只有**第一种**算 solved
> （`win._WIN_NAME_RE` 白名单式匹配）。早先 `_win_files()` 只排除 `_key` 后缀，
> 扫币记录会被当成命中记录：`meta.win` 回显成扫币的 `status`/`txid`，而且**只要存在
> 任何一条扫币记录 `meta.solved` 就为真**——claim/heartbeat/status 随即向全场广播
> solved，整个农场停摆。以前扫币只发生在命中之后（有扫币记录必有真命中）才没炸；
> 失败路径补扫会在**未 solved** 的库上落扫币记录，所以这条不变量现在是硬要求
> （`test_sweep.py` §7 有回归钉子）。

---

## 9. POST `/api/chunks/{id}/release`

旋转预算打满 / 放弃时：保存进度、回退 `pending`、删除 lease。对应 luckfind 的 park。

```sh
curl -X POST http://{hub_ip}:42069/api/chunks/4/release \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "mac-mini", "current_hex": "0000...c0aa..."}'
```

**请求体**（同 heartbeat 的 `ChunkUpdate`）：`worker_id` 必填，进度字段可选。

**200**

```json
{ "ok": true }
```

### 副作用（`PuzzleService.release` + `routes.py::release`）

- 校验归属（404/409）。
- 若带 `current_hex`/`end_hex`：保存进度（`current` 或 `end` 对应列）+ `status = pending`；
  都不带则仅 `status = pending`。
- **删除 lease**。
- 清方向缓存。

> release 与 done 的关键区别：release 把 chunk **还回 pending 池**（下一次 claim 会被
> 再领走，从保存的 `current`/`end` 续扫），done 则终态化。若重复扫描（如 worker 忘了
> 自己在扫）一个已 release 的 chunk，后续请求同样 404。
>
> **pow（Phase 2）**：有 active pow 任务（§21）的 chunk 无部分 credit——park 字段被忽略，
> 整窗原样回 pending（窗口本就冻结在认领快照 `[x,y)`）、active task 取消；别的 worker
> 重新 claim 会带**全新 task** 从头扫。无 active task 的 chunk（没带 pow / 总闸关 / 窄窗）照旧保存进度回退。

---

## 10. GET `/api/split`

管理端：把**宽度最大的 pending chunk** 随机拆成两片。选择口径 `end−current`
倒序取 top `count`，**只拆 pending**（running 有 lease 在跑中不能拆、finished
宽度为 0 本就不会进 top）。每块用 `random_split_point` 随机切一个点成两片：
原行保留为左片 `[cur, d)`，右片 `[d, end)` 以 `meta.next_id` 插新行。

用于把满宽（2^47）大块预先拆小、减少运行期拆分压力 —— 等价离线
`random_split.py`，但在 hub 进程内在线跑，遵循单写者约定。

```sh
curl 'http://{hub_ip}:42069/api/split?count=10000'
```

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `count` | int | `10000` | 取 end−current 倒序后的前多少块（`ge=1, le=MAX_CHUNKS`） |

**异步后台任务**：exact top-k 要全扫 pending chunk（16.7M 行实测 ≈ 19s），
不能阻塞请求，所以本端点只**启动**后台拆分并立刻返回 `accepted`；正在跑的
任务会被拒绝（`accepted: false`）。进度与结果经 `/api/status` 广播：
`split_running`（是否在跑）、`last_split`（最近一次结果）。

**200（已启动）**

```json
{ "accepted": true, "running": true }
```

**200（已在跑，本次被拒）**

```json
{ "accepted": false, "reason": "已有拆分任务进行中" }
```

拆分完成后，`/api/status` 附带最近一次结果（**`last_split`**）：

```json
{ "split": 10000, "skipped": 0 }
```

`split` = 实际拆分的块数；`skipped` = 扫描到但写事务内已被并发
claim/reclaim 改走、或宽度已变（含单片）而跳过的块。拆到 MAX_CHUNKS 上限等
情形带 `reason`。

**副作用**（`puzzle.py` `PuzzleService.split` + `routes.py`）：

- 只读扫描阶段（WAL 不持写锁）用最小堆维护 top-k，避免对 8.4M 行排序。
- 写阶段短事务：每个选中块 `UPDATE end`（左片）+ `INSERT` 右片，`meta.next_id`
  与 `total_chunks` 各 +1；拆分只在 `MAX_CHUNKS` 名额内进行，超出则跳过。
- 同步 `small_chunks` 注册表（左/右片宽度变化后重新判定）。
- 已 solved 或 `total_chunks ≥ MAX_CHUNKS` 时直接返回 `split: 0`。

---

## 11. POST `/api/prune`

管理端：**清理所有 finished chunk**。hub 进程内在线跑（hub 是唯一写者，直接
写库不冲突）：只删 `status=2` 的 finished，
pending/running 保持原样。删除后同步 `meta.total_chunks` = 剩余行数、
`completed_chunks` 归零，并顺带清 hub 自有表（`small_chunks` / `chunk_claims`）
里指向已删 chunk 的孤儿行；`worker_leases` 绝不碰（finished 本不该有 lease）。
`meta.next_id` 是单调 id 分配器，**不重置**。

```sh
curl -X POST 'http://{hub_ip}:42069/api/prune'
```

**异步后台任务**：DELETE 全量 finished（可能百万行）+ 同步 meta，放同步请求里
会让 HTTP 干等、写锁期间并发 claim/heartbeat 也会排队，所以本端点只**启动**
后台清理并立刻返回 `accepted`；正在跑的任务会被拒绝（`accepted: false`）。
进度与结果经 `/api/status` 广播：`prune_running`（是否在跑）、`last_prune`
（最近一次结果）。

**200（已启动）**

```json
{ "accepted": true, "running": true }
```

**200（已在跑，本次被拒）**

```json
{ "accepted": false, "reason": "已有清理任务进行中" }
```

清理完成后，`/api/status` 附带最近一次结果（**`last_prune`**）：

```json
{ "pruned": 29, "kept": 554130, "before": { "pending": 554125, "running": 5, "finished": 29 } }
```

`pruned` = 实际删除的 finished 块数（为 0 即无清理项）；`kept` = 保留的
pending+running 数；`before` = 清理前的状态分布。

**副作用**（`puzzle.py` `PuzzleService.prune` + `routes.py`）：

- `before` 计数仅供报告；无 finished 时 `pruned: 0`，`meta` 不更新（终态事务因
  删 0 行跳过，零状态变化）。
- **分批删**：finished 按 `BATCH=50_000` 行一批、每批独立短事务提交，单次写锁
  占用控制在批内——并发 claim/heartbeat/done 不会因长写锁撞 `busy_timeout` 报 500。
- **终态事务**：事务内重新计数余量 → `meta.total_chunks` = 实际 pending+running，
  `completed_chunks` 归零；孤儿清理（`small_chunks` / `chunk_claims` 指向已删
  chunk 的行）+ `meta` 同步原子完成。`meta.total_chunks` 用事务内读数回写，
  绝不用事务外预读的旧值覆盖并发写入。
- keys 进度（`total_keys` / `finished_keys`）与 finished 行数无关：
  `remaining_keys` 只 Σ(end−current)，finished 块 current==end 贡献 0，删除后
  无需重算——前端进度条不受影响。
- 已完成块占据的 `MAX_CHUNKS` 名额随删除释放，运行期拆分可继续。

---

## 12. 状态机一览

```
                   claim（可能先拆分）
  pending ───────────────────────────► running（+ lease）
     ▲                                   │
     │ release（保存进度）                │ heartbeat（刷新 lease + 可选存进度）
     │                                   │
     │                                   ▼
     └──────────────────────────────── done / 扫完（status=finished, current=end, 删 lease）

  此外：running 的 heartbeat 超过 RECLAIM_TIMEOUT（默认 120s）→ hub 回收
  （回退 pending + 删 lease，保留 current）；hub 启动时回收**超过超时没心跳**的
  lease（用 `RECLAIM_TIMEOUT` 而非 `0`——快速重启对在跑 worker 透明），孤儿与空
  pending 照常处理。

  **pow（Phase 2；pow 默认可用，客户端 claim 时自选）**：带 active pow 任务的 running 窗口是特例——
  heartbeat 只续租不存进度，故不走「保存进度」边；其收敛只有两条：`POST /api/pow`
  成功（→ finished，见 §21.3），或 active task 被取消（release 弃窗 / win / reclaim /
  rollback / merge，行回 pending 或终态化）。图内 done 边对这类 chunk 无效（409）。
```

---

## 13. 与 luckfind 客户端的对应（`src/remote.rs`）

| hub 端点 | luckfind 调用点 | 参数来源 |
|---|---|---|
| `GET /api/status` | `remote.rs::connect`；`remote.rs::ticker` | 启动校验 + 每 10s 状态行；`meta.solved` → 启动即退出 |
| `POST /api/chunks/claim` | `HubClient::claim`，调用点在 `remote_worker`（CPU）/ `remote_gpu_worker`（GPU） | 恒 `count=1`；响应 `solved` → 停止 |
| `POST .../heartbeat` | `HubClient::heartbeat`，调用点在 `remote_worker` 的 `on_position` / `on_proof` 闭包、`remote_gpu_worker` 的两处 | 每 30s 携带方向对应进度字段 + keys/rate；**pow 窗口每命中一个 proof 额外立即发一次**（带 `proofs_done`，不带位置）；响应 `solved` → 提前放弃 |
| `POST /api/win` | `HubClient::win`（命中分支，取代 done） | 命中时 `{worker_id, chunk_id, private_key?}`——`private_key` = 命中私钥 64 位小写 hex，**只在 auth 轨带**（`HubClient::win_body`，匿名明文轨省略） |
| `POST /api/pow` | `HubClient::pow`，调用点在 pow 窗口扫完后的收敛分支 | `{worker_id, task_id, chunk_id, hashed_proof_key}`；proof 集齐后由 `converge_pow` 算出全窗 digest（§21） |
| `POST .../done` | `HubClient::done`，调用点在两处 worker 主循环 | 整段扫完；**有 active pow 任务的窗口不调**（409，改走 `/api/pow`） |
| `POST .../release` | `HubClient::release` | 旋转/SIGINT/无效起点/seed 失败 |

---

## 14. 参考

- 端点与模型定义：`backend/app/routes.py`
- 服务层（claim/heartbeat/done/win/release/reclaim/status）：`backend/app/puzzle.py`
- win 记录文件（solved 标记）：`backend/app/win.py`
- pow 纯逻辑（proof keys/digest，Phase 2）：`backend/app/powproof.py`；`claim_tasks` 表
  DDL 见 `backend/app/db.py` / `scripts/schema.py`（HUB_OWN_SQL 双镜像）
- 回收循环与异常处理器：`backend/app/main.py`
- 配置（`RECLAIM_TIMEOUT` / `RECLAIM_INTERVAL` / `MAX_CLAIM_COUNT`）：`backend/app/config.py`
- 瞬态指标缓存：`backend/app/metrics.py`、`direction.py`
- 保留区间内存缓存：`backend/app/ranges.py`

> §13 中 `src/remote.rs` 指 luckfind 客户端（消费方）的实现，位于 luckfind 仓库的
> `crates/luckfind/src/remote.rs`。

---

## 15. POST `/api/auth`（Phase 1 客户端登记）

明文握手 + **加密信封响应**（`docs/client-auth.md` §1.3；AEAD 信封已定版为 v1 ECIES，
2026-09，`app/envelope.py`）。客户端把自己登记进 hub.db `clients` 表，并从信封里解出 hub 的
Nostr ID。幂等：每次启动重复调用只刷新档案、不派活。

> **信封（v1 ECIES，`envelope.py`）**：请求仍为明文登记；hub 每请求生成一把一次性 ECDH
> 密钥（`ephemeral_pubkey`），把 `{hub_pubkey, server_time}` 用 **AES-256-GCM** 加密到
> 该 client 的 pubkey 上（`key = SHA-256(ECDH 点裸 x)`，双方对 x-only 做 even 升点；aad =
> client pubkey 32B）。`hub_pubkey`/`server_time` **只在密文内**，明文响应不含。客户端用
> 本地私钥 + 信封的 `ephemeral_pubkey` 解密——解得开 ⇔ 声明的 pubkey 与私钥匹配，然后
> 学到的 hub ID 作 TOFU 持久化（luckfind 侧 `hub.json`；Rust 镜像 `src/clientauth.rs`）。
> 解不开（tag 校验失败）⇔ 包不是发给这把私钥的 → 客户端拒绝。

```sh
curl -X POST http://{hub_ip}:42069/api/auth \
  -H 'Content-Type: application/json' \
  -d '{"pubkey": "npub1… 或 64-hex", "name": "mac-mini", "capability": 2199023255552, "version": 1}'
```

**请求体**（`AuthRequest`，`routes.py`）

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `pubkey` | string | ✓ | client Nostr 公钥：**64-hex（大小写均可）或 `npub1…`**，服务端 `normalize_pubkey` 归一化为小写 64-hex 存 clients 主键（非法 → 422） |
| `name` | string? | — | 展示名/昵称 1–128 字符（**旧自由文本 `worker_id` 迁移成它**，进 `clients.name`，UI 显示、见 §1 worker_id 双语义）；显式传 `null` 清空 |
| `capability` | int? | — | 声明的能力值（同 §5 claim 语义，≥0）；0 或缺省 = 用配置默认。**存原始值**；省略则不覆盖旧值 |
| `version` | int? | — | 协议版本（≥0），便于后续演进 |

**200**

```json
{
  "ok": true,
  "pubkey": "a99c32db9491d2caf033a626cefd76bec2889e4a148b21b80158c6fff4eda587",
  "auth": {
    "v": 1,
    "ephemeral_pubkey": "<64hex 一次性公钥（x-only）>",
    "nonce": "<24hex>",
    "ciphertext": "<hex ct‖16B tag>"
  },
  "client": {
    "pubkey": "a99c32db9491d2caf033a626cefd76bec2889e4a148b21b80158c6fff4eda587",
    "name": "mac-mini",
    "ip": "192.168.1.10",
    "capability": 2199023255552,
    "version": 1,
    "total_keys": 0,
    "last_work_at": null,
    "last_login_at": "2026-09-06 05:11:54",
    "registered_at": "2026-09-06 05:10:00",
    "updated_at": "2026-09-06 05:11:54"
  }
}
```

被加密的明文载荷（解出后是 UTF-8 JSON）：

```json
{ "hub_pubkey": "a8c9d8768a894d4d1ea6aa304e4aec8a8578f4c6c58dec8a061b160ed2c9b405",
  "server_time": "2026-09-06 05:11:54" }
```

**语义**

- `pubkey` = 归一化小写 64-hex（clients 主键）echo；`auth` = 加密信封（字段见上）。
  `client` = UPSERT 后的档案行。
- name/capability/version 只在**显式提交**时覆盖旧值（区分"省略"与"显式传 0/null"，靠 Pydantic
  `model_fields_set`）：省略 `capability` 保留旧值，显式 `capability: 0` 覆盖为 0；`name` 显式
  传 `null` 清空。
- 恒刷新 `ip` / `last_login_at` / `updated_at`（`ip` = 请求来源 IP 或 `X-Client-IP`，同其它端点）；
  `last_work_at`（"真正干活"的最近时间）**auth 不碰**——那是 heartbeat 进度合并 / Phase 2 pow
  才写的写入点，新行先为 null（时间列分工见 `docs/client-auth.md` §1.2）。
  `server_time`（信封内）与全库一致为 `YYYY-MM-DD HH:MM:SS` UTC 串，可直接与 `updated_at`
  字符串比较。
- 信封内 `hub_pubkey` 是 hub 自己的 Nostr 公钥（`app/identity.py`，缺文件首启自动生成）。客户端
  解出后应持久保存它（TOFU），作为加密阶段的对端公钥——此后业务 POST 走 **§20 transport
  envelope（v2 静态信道）**，`hub_pubkey` 只存内存即可（vanity_worker 每启动 auth 重拿；luckfind
  落 `hub.json`）。
- **登记前过名单门**（§17）：命中 whitelist/blacklist → **403**，档案不落库。

**错误**：403（名单拒绝，detail 见 §17）· 422（pubkey 非 hex 非 npub、**形态合法但不在
secp256k1 曲线上**——无法加密信封；name/capability/version 非法）。
> 判据与信封加密同路径（`envelope._even_lift`）：能过 422 ⇔ `encrypt_for` 不会因该
> pubkey 炸成 500。登记行（clients upsert）在建好信封之后才写，校验失败的请求零副作用。

---

## 16. GET `/api/clients`

列出已登记 client（= 调过 `POST /api/auth` 的设备档案，hub.db `clients` 表），按 `updated_at`
倒序。**纯 clients 读**：不 JOIN telemetry、不读工作库。

```sh
curl http://{hub_ip}:42069/api/clients
```

**200**

```json
{ "clients": [ { "pubkey": "…", "name": "mac-mini", "ip": "192.168.1.10",
                  "capability": 2199023255552, "version": 1, "total_keys": 0,
                  "last_work_at": "…", "last_login_at": "…", "registered_at": "…", "updated_at": "…" } ] }
```

> 与 `GET /api/devices`（= 上报过 telemetry 的机器）是**两份互补列表**：clients 是 auth 登记的
> 身份档案（跨 puzzle / 跨重启存活），devices 是机器级遥测在册设备；两者 `worker_id`→pubkey 的
> 合并口径待 `docs/client-auth.md` 待决清单定稿。

---

## 17. whitelist / blacklist 名单（登记过滤）

`POST /api/auth` 前的可选预授权/拉黑门（`app/authlist.py`）。**hub 数据目录里有名单文件才启用**，
没有 = 放行（局域网默认全开）。

| 配置键 | env | 默认路径（相对 `backend/`） |
|---|---|---|
| `[auth] identity_file` | `LANHUB_IDENTITY_FILE` | `data/identity.json` |
| `[auth] whitelist` | `LANHUB_WHITELIST` | `data/whitelist` |
| `[auth] blacklist` | `LANHUB_BLACKLIST` | `data/blacklist` |

名单文件（`backend/data/` 下，gitignored，操作者手放）约定：

- 纯文本每行一个 pubkey——**64-hex 或 `npub1…` 都行**（`normalize_pubkey` 归一化为小写 hex 再
  比较）；`#` 整行/行尾注释与空行忽略。
- 非法行（既非 hex 也非 npub）记 warning 并跳过，不炸整次 auth——黑名单里一行拼错的后果是
  "该条不生效"，用日志暴露。

判定：

- whitelist 文件存在（**即使空**）→ 该 pubkey 必须在列，否则 `403 "不在白名单"`；
- blacklist 文件存在 → 不得在列，否则 `403 "在黑名单"`；
- 两表都在 → **blacklist 优先**（显式禁入盖过白名单）；任一文件缺失 = 该轴不过滤。

每次请求实时读文件（名单小、改免重启即生效）。启动时若有 whitelist 而 0 有效条会打醒目告警
（当前将拒绝所有登记）。名单状态也在 hub 启动日志打印（`[auth] whitelist 启用（N 条）`）。

---

## 18. POST `/api/merge-btcpuzzle-info`

并入外部 pool 扫过的区间（**管理端专属**，需 `adminauth.AdminGuard` 凭证：`X-Admin-Token`
头或 `lanhub_admin` cookie，见 §24）。场景：部分 PC 在跑 btcpuzzle.info 的 pool，约 6h 完成一个
区间任务后 pool 返回一个 **range 前缀**；这段 keys 对 hub 已是「已扫」，不再派给本地 worker
重扫。**同步**：请求等合并完成，直接返回本次变更统计。

### 请求：三种互斥形式

btcpuzzle 的 range 只暴露一个 hex 前缀（如 `3f4f`，表示 `3f4f0000 ~ 3f4fffff` 全部完成），
让人自己补零再算绝对 key 极易错一位——所以 hub 内置展开，三种形式都归一化成 `[start, end)`
后走同一个 `PuzzleService.merge_btcpuzzle`：

```json
{ "range_hex": "3f4f" }                       // btcpuzzle 前缀
{ "start_hex": "0x…", "end_hex": "0x…" }      // 绝对区间，end 独占
{ "start_hex": "0x…", "count": 65536 }        // 从 start 起覆盖 count 个 key
```

- `range_hex`：按当前工作库的 **key hex 宽度**补零展开——宽度 = `max(len(hex(range_start)),
  len(hex(range_end-1)))`，`start = 前缀 << 4*(width-len)`，`end = (前缀+1) << 4*(width-len)`。
  即 8 位 key 空间（如总范围 `10000001~4fffffff`）下 `3f4f` ⇒ `[0x3f4f0000, 0x3f500000)`；
  p71 的 18 位 key 空间对应展开到 18 位。`0x` 前缀、大小写都认；前缀位数超过 key 宽度 → 400。
- `start_hex` / `end_hex`：32 字节大端键 hex（可短、可 `0x` 前缀，见 §1「字段约定」）。
- `start_hex` + `count`：`end = start + count`（count 为十进制，≥1）。
- 三种形式**互斥**（`range_hex` 与其它键同给、`end_hex` 与 `count` 同给 → 400）。
- `dry_run: true`：只解析、不写库，返回解析结果（见下），管理页据此先预览再确认。
- `npub`（可选，`npub1…` 或 64-hex）：**运行了该 range 的 client**。hub 用
  `nostr.normalize_pubkey` 归一化并检查 clients 表已有该行——未登记/格式错 → **400**，
  且发生在写库之前（不会出现「区间并进去了、工作量没记上」）。给了 npub 时，真合并成功后
  把**本次实际并入工作库的 keys**（响应里的 `keys_scanned`，不是 range 全宽）累进该 client
  的 `clients.total_keys`，并刷新 `last_work_at`（`clients.record_merged`）。用
  `keys_scanned` 是为了幂等：重复并入同一区间它为 0，账本不会双计；已被本地扫掉的部分也
  不重复计。`total_keys` 是 SQLite INTEGER（int64）：p71 的大 range 前缀可能让
  `keys_scanned` 超过 2^63−1，此时账本**饱和**在该上限（响应带 `credit.saturated: true`，
  `credit.keys` 是真实入账值），merge 本身照常完成——绝不因为记账溢出把一次已提交的合并
  变成 500。留空 = 只合并不记账（旧行为）。

区间须满足 `range_start ≤ start < end ≤ range_end`（当前 puzzle 的 meta 密钥区间），
否则 `400`。响应里的 `form`（`range_hex` / `start_end` / `start_count`）与
`key_hex_digits` 回述 hub 实际采用的解析方式。

### 语义（`PuzzleService.merge_btcpuzzle`，`puzzle.py`）

chunk 的 `[current, end)` 恒为剩余待扫区间，本操作 = 把 `[start, end)` 从所有重叠 chunk 的剩余
覆盖里**减掉**（重叠取 `lo=max(current,start)`、`hi=min(end,end_pool)`）：

| 重叠形态 | 结果 |
|---|---|
| 整块被盖住（`lo≤current` 且 `hi≥end`） | 标 `finished`：`current=end, status=2`，`completed_chunks+1` |
| 只盖头部（`lo≤current < hi < end`） | 推进 `current=hi`，保持 `pending`（保留 `[hi, end)`） |
| 只盖尾部（`current < lo < hi=end`） | 收缩 `end=lo`，保持 `pending`（保留 `[current, lo)`） |
| 中部重叠（`current<lo<hi<end`） | 拆两片：本行留 `[current, lo)`，以 `next_id` 新行 `[hi, end)`（`total_chunks+1` / `next_id+1`） |

区间内 running（带 lease）chunk 也一并处理并**删 lease 释放**——整块覆盖终态化 finished、部分覆盖
截断回 pending；worker 下次 heartbeat 404 自行放弃、重新 claim，进度由 `current`/`end` 保留（hub 是
唯一写者，直接改库不违反该约定）。被 merge **拆片**（中部重叠、产生新行）的 chunk 同时
**清掉 `chunk_claims` 认领快照**：快照的 `[pre_current, pre_end)` 与新行重叠，留着它之后
rollback 会把已并入区间复活成第二份 pending（双扫/双计）。**单纯边缘截断保留快照**——
没有新行，rollback 至多把该 chunk 的已并入段重扫一遍，不会重叠；这样「防 worker 多报
current」的回退能力不会因为一次无关的 merge 消失。管理端 `/api/split` 拆片同样清快照
（`PuzzleService.split` / `scripts/random_split.py`）。
幂等：同一区间重跑 ≈ 0 变更（已 finished / 已截断到不再重叠的行自然跳过）。并发策略同
reclaim/split：候选扫描只读、写阶段短事务 + 守卫式重读。

### 响应

dry-run（`dry_run: true`，不写库）：

```json
{
  "ok": true, "dry_run": true,
  "form": "range_hex",            // 实际采用的输入形式
  "key_hex_digits": 8,            // 当前工作库的 key hex 宽度（range 前缀据此展开）
  "scanned": { "start_hex": "…", "end_hex": "…" },   // hub 解析出的绝对区间（end 不含）
  "keys": "65536",                // 区间覆盖的 key 数（十进制字符串，可超 JS 安全整数）
  "credit": {                     // 记账目标；没填 npub 时是 null
    "pubkey": "64 位小写 hex",
    "npub": "规范 npub1…（不信任请求里的写法）",
    "name": "auth 昵称或 null"
  }
}
```

真合并：

```json
{
  "ok": true,
  "form": "start_end",
  "key_hex_digits": 18,
  "scanned": { "start_hex": "…", "end_hex": "…" },
  "keys_scanned": "400",          // 十进制字符串（精确；本次并入的已扫 keys = 剩余 keys 减少量）
  "finished_chunks": 2,           // 整块被盖住 → 标 finished 的块数
  "truncated_chunks": 0,          // 头/尾被盖住 → 推进 current 或收缩 end 的块数
  "split_chunks": 0,              // pool 区间落单块中部 → 拆成两片的块数
  "leases_released": 0,           // 被释放（删除）的 running lease 数
  "skipped_chunks": 0,            // 与区间重叠但已 finished / 空剩余 / 被并发改走的行数
  "credit": {                     // 没填 npub 时 null；keys = 本次**真实记进** total_keys 的值
    "pubkey": "…", "npub": "npub1…", "name": "pc-1 或 null",
    "keys": "400",                // = keys_scanned（重复合并为 "0"）
    "saturated": true             // 仅在 total_keys 撞到 SQLite INTEGER 上限（2^63−1）时出现
  }
}
```

### 错误

| 状态码 | 触发 | 响应体 |
|---|---|---|
| **400** | `start ≥ end`、形式混用、**没给 `start_hex`/`range_hex`**（缺形式）、前缀超 key 宽度、区间超出 meta 密钥区间（疑换错 puzzle / 颠倒参数），或 `npub` 不是已登记 client | `{"detail": "merge 区间 …"}` / `{"detail": "npub 不是已登记的 client …"}` |
| **401** | 缺/错管理凭证（`admin_guard`） | `{"detail": "管理凭证无效或已过期，请重新登录"}` |
| **422** | 字段格式错：hex 不符合 `^(0[xX])?[0-9a-fA-F]{1,64}$`、`count < 1`、字段超长 | FastAPI 默认校验错误结构 |
| **503** | 管理功能未启用（缺 `data/admin.json`） | `{"detail": "管理功能未启用 …"}` |

---

## 19. 保留区间：POST `/api/claim-range` / POST `/api/heartbeat-range`

客户端直扫一段 `[start, end)` keyspace（如外部 pool 整段任务，不走 §5 chunk claim）时，
先用 `claim-range` 在 hub 内存**保留**该区间，并周期性 `heartbeat-range` 续期——表示
「这段我正在扫，别再派给本地 worker」。hub 的常规 chunk claim（§5）会跳过与任一**活动**
保留区间相交的 pending chunk（`puzzle.py` 的 `_is_reserved`，**整块跳过**，不按保留区间
精确切片）。保留区间**纯内存**（`app/ranges.py`，与 rate/keys 同级）、不落库、hub 重启
即清零；多客户端可各保留多段，互不冲突。

### 保留区间存活

- 键 = `(worker_id, range_id)`——range_id 由各 worker 自行命名（1–64 字符），互不冲突。
- **有效性**：自最近一次心跳起 `[range] timeout_seconds` 内有效（默认 **2160s = 36 分钟**；
  env `LANHUB_RANGE_TIMEOUT`）。超时无心跳 → 失效：claim 恢复派发相交 chunk、区间可被
  新的 claim-range 覆盖。**客户端心跳间隔应明显小于该值。**
- 同 `(worker_id, range_id)` 重复 claim-range = 刷新边界并续期（幂等）；heartbeat 命中已
  过期但未清理的同名区间 = 复活续期。不同 worker 可保留重叠区间（客户端自行协调）。
- 与 §18 merge-btcpuzzle-info 衔接：直扫完成把区间并入工作库（finished / 截断）后，
  重叠 chunk 失效，hub 自动恢复派发。

### POST `/api/claim-range`

```sh
curl -X POST http://{hub_ip}:42069/api/claim-range \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "btcpuzzle-worker", "range_id": "job-47", "start_hex": "0x…", "end_hex": "0x…"}'
```

**请求体**（`RangeClaimRequest`，`routes.py`）

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `worker_id` | string | ✓ | 1–64 字符（owner，heartbeat 须一致） |
| `range_id` | string | ✓ | 1–64 字符（该 worker 自定义，同 worker 内唯一） |
| `start_hex` | string | ✓ | 保留区间下界（32 字节大端键 hex，规则见 §1） |
| `end_hex` | string | ✓ | 保留区间独占上界（同上）；须 `start < end` |

**200**

```json
{
  "ok": true,
  "range": {
    "worker_id": "btcpuzzle-worker",
    "range_id": "job-47",
    "start_hex": "0000…",
    "end_hex": "0000…",
    "claimed_at": "2026-09-09 04:00:00",
    "heartbeat_at": "2026-09-09 04:00:00",
    "expires_at": "2026-09-09 04:36:00"
  }
}
```

边界不校验是否落在当前 puzzle 的 meta 密钥区间（保留是纯内存、跨 puzzle 存活的本意）；
`start >= end` → **400**。

### POST `/api/heartbeat-range`

```sh
curl -X POST http://{hub_ip}:42069/api/heartbeat-range \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "btcpuzzle-worker", "range_id": "job-47"}'
```

**请求体**（`RangeHeartbeatRequest`）：`worker_id` + `range_id`（约束同上）。

**200**：`{"ok": true, "range": {…同 claim-range 快照，heartbeat_at/expires_at 已刷新}}`

**404**：该 `(worker_id, range_id)` 未保留（从未 claim / 已失效）——客户端应重新
`claim-range`。

### 全局终止时的响应：HTTP 410 Gone

直扫客户端不走 chunk lease，拿不到 claim/heartbeat 的 `solved` 信号，所以管理页
「终止所有 client」（§24.7）生效时这两个端点直接拒绝：

```json
410
{
  "detail": "管理员已远程终止所有 client 的运行；…",
  "code": "TERMINATED",
  "terminated": true,
  "termination": { …同 §5 的 termination 记录… }
}
```

判定发生在任何区间登记/续期之前——旧区间在内存里到期自然消失，恢复运行后客户端
需重新 `claim-range`。终止不影响 `/api/win` 与已登记区间的收尾上报。

> 常规 claim 响应不受保留区间影响（照常返回 granted/chunks/solved）；只是其返回的
> chunk 保证不与任何活动保留区间相交。`GET /api/status` 顶层 `ranges[]`（§3）可查看
> 当前正被保留的区间。

---

## 20. transport envelope（v2 静态信道，业务端点加密层）

§15 auth 落地后，**已登记 client**（`clients` 表有行）可以选择把全部业务 POST 走加密信道：
请求体包成 v2 静态 ECDH 信封、响应体 hub 加密回。这是**透明传输层**（`app/transport.py` 的
`WireMiddleware` + `app/wire.py` 纯逻辑），claim/heartbeat/done/win/release 等端点自身不感知
加解密——路由收到的始终是明文 JSON。

> **与 §15 的接力**：auth 响应信封（v1 ECIES，一次性 eph）只是「登记 + 学 hub 公钥」的一次性
> 握手；此后业务交互改用 **v2 静态信道**——client 与 hub 各持对方静态公钥，独立算出同一把
> pair-key `K = SHA-256( x(ECDH(本地私钥, even-lift(对端 x-only 公钥))) )`（对 x-only 做 even
> 升点，与 §15 `envelope._even_lift` 同一路径），AES-256-GCM 加解密。v2 与 v1 的差别：对端是
> **静态**公钥而非一次性 eph → hub 解得开 ⇔ 请求确实出自持该 client 私钥的机器（§15 的 v1 只
> 证明「收件人 hub 能解开」，不证明发送者是谁）。

**请求信封**（client→hub）：外层 `{ "pubkey": <client 64-hex>, "enc": {…} }`，`enc` 内层 =
`{ "v": 2, "nonce": <24hex = 12B 随机>, "ciphertext": <hex ct‖16B tag> }`；plaintext = **原端点
body 的 UTF-8 JSON**；aad = 发送方 = client pubkey 32B。

**响应信封**（hub→client）：body = `{ "enc": {…同 v2…} }`；plaintext = **原端点结果 dict**（含
4xx/422 的 `{detail}` 错误体）；aad = 发送方 = hub pubkey 32B。状态码保留原样——客户端照旧按
状态码判 lease 丢失（404/409 放弃等），只对想看的 body 解密。

**触发条件**：`POST` + `/api/…`（`/api/auth` 除外）+ 请求体带 `enc`。明文旧请求（不带 `enc`）
全程直通、响应不加密；`GET /api/status`、`/api/telemetry`、管理 GET、前端浏览器照旧明文——
**匿名昵称轨与旧客户端零改动**。

**校验顺序**（`wire.unwrap`，任一失败直接明文 `{"detail": …}` 错误，不加密）：
pubkey 归一化非法 → **400**；pubkey **未登记**（`clients` 表无行）→ **403**；信封**解密失败**
（非 v2 / 篡改 / 不是发给这把 hub 私钥）→ **400**；内层不是合法 JSON 对象 → **400**；内层
`worker_id`（若出现）归一化 **≠ 信封 pubkey**（或竟是匿名昵称）→ **403**（防已登记 client A
借 A 的信封冒 B 的 worker_id 摸 B 的 lease——已登记 client 干活必须用自身 pubkey 作 worker_id）。

**客户端镜像**：luckfind Rust `crates/luckfind/src/clientauth.rs`（`static_key`/`encrypt_to_peer`/
`decrypt_from_peer`，`remote.rs` 的 `maybe_authenticate` 控制开关）与
`/Users/jerin/Dev/scripts/vanity_worker.py`（`load_identity`/`auth_register`，纯 stdlib + 可选
coincurve/cryptography）。**identity.json 存在 → auth 轨 + 全业务信封；缺失 → 明文匿名昵称**
（用户 2026-09 拍板：opt-in by omission；身份文件在但缺加密库/不自洽 → 显式报错退出，绝不
静默降级明文）。三端信封逐字节一致，确定性向量锁在 `backend/scripts/test_wire.py` 与
`clientauth.rs` 的 `#[test]`。

**实现注记**：`app/transport.py` 是 `BaseHTTPMiddleware`，在 main.py 里先于 CORS 注册（CORS 保持
最外层，错误响应也带 CORS 头）；解密后覆写 `request._body` 让路由读到明文；响应侧先排干流式
body 再加密（非 JSON 响应无法可靠加密 → 原样直通并告警）。hub 自身身份经 `identity.ensure` 在
lifespan 就绪。

---

## 21. 工作量证明：claim 自选 task + POST `/api/pow`（Phase 2）

btcpuzzle.info 式 proof-of-work：在**物理拆分交出的窗口**上叠加"验证确实扫过近全窗"，堵
Phase 1 的信任洞——已登记（auth 轨）client 的 heartbeat/done/release **自报进度**，hub 不
验证它真扫过 keyspace（恶意/出错 worker 可跳段、把没算过的 keys 记成 finished）。

**默认开启，但是 per-claim 的客户端选择**：pow 不是全局强制的 hub 模式，而是 claim 请求
里的一个字段。`POST /api/chunks/claim` 带 `"pow": true`（且 `worker_id` 是已登记 pubkey）
→ 本次交出的窗口附带 `task`、收敛走 `/api/pow`；**缺省 `pow=false`** → 普通 claim，
done/release/heartbeat 全照 §5-9 旧语义，旧客户端零改动。hub 侧只保留一个**紧急回退
总闸** `[pow] enabled`（默认 `true`，env `LANHUB_POW_ENABLED`）：置 false 时 claim 不挂
task（带 `pow` 的请求静默退化）、`/api/pow` 404、已发出的 active 任务立即失效——用于
真机验证出问题时的整队回退，语义与"无 pow"逐字节一致。配套 `sentinel_ends`（默认 true，
`LANHUB_POW_SENTINEL_ENDS`），见 `backend/config.toml` 的 `[pow]` 段。**proof keys 数不是
配置项**（唯一真值 = `powproof.PROOF_COUNT`，现 6），任务里也**不带 count 字段**——客户端
按 `proof_hash160s` 数组长度走；去掉旋钮的理由见 §21.1 末。

只对**已登记（auth 轨）client**收验：`worker_id` 归一化后是 `clients` 表已登记 pubkey 的
窗口才挂任务；匿名昵称轨即使带 `"pow": true` 也直接 **400**（让客户端明确知道自己没进
verified 轨，而不是静默退化）。

### 21.1 证明模型（claim 响应附带 task）

交出的窗口 `[x, y)` == running chunk 行此刻的 `[current, end)`（物理拆分保证：内切窗口的
running 行已收缩到窗口、整块直交的行就是 `[cur, end)`）。hub 在 `(x, y)` 内挑
`PROOF_COUNT`（6）个**互异 interior** 的 32B-BE proof keys（== 候选私钥）；`sentinel_ends=true`
时 `k0 = x+1`、`k_last = y−1`（**逼客户端扫到紧贴两端**，否则随机点平均只逼 ~(N−1)/N 窗）。
对每个 `k_i` 公布 `hash160(compressed secp256k1 pubkey(k_i))`——正是 worker 逐 key
扫描时本来就在做的比较：客户端把 6 个 proof 地址与真实 target **一起比**（每 key 7 次 hash160
比对，开销可忽略），扫到哪个 key 命中即**当场知道该 key 值**，集齐后提交
`HashedProofKey = SHA256(升序 32B-BE concat)`。

**为什么个数写死、任务不带 count**：proof 个数是协议常量而非调参——客户端候选缓冲固定
78 槽（槽 0 = 真实 target，槽 1..=N = proof），N 一旦配到 77 以上，客户端只能判"任务畸形"
→ 弃窗 → hub 重派 → 再畸形，无界翻搅。留一个能把自己配坏的旋钮不划算：个数唯一真值 =
`powproof.PROOF_COUNT`，客户端按数组长度走，两边天然一致。

hub **只落 `expected_digest`（SHA-256 单向）与 6 个 hash160，绝不落裸 proof keys**——库泄漏
推不出 proof keys，worker 无法只奔着 proof 位置跳扫（裸 keys 出生成函数即弃，见
`backend/app/powproof.py`）。digest 相等 ⇔ 扫到最右 proof（≥ y−1）⇒ 近全窗。

### 21.2 claim 挂载 + 窗口冻结（强制语义）

**挂载条件**（全部满足才挂，任一不满足 → 该项无 `task`、按无 pow 语义放行）：
本次 claim 的 `pow=true` 且 `pow_enabled=true`（紧急总闸）且 `worker_id` 是已登记 pubkey
且窗口宽 `y−x ≥ PROOF_COUNT+1`。太窄的窗（keyspace 近耗尽的末片才出现）不挂、plain done
直过；**该 client 也不会因这次 claim 被置 pow 模式**（`pow_mode` 只在真挂上任务时置位，
不会白丢普通轨的弱累计）。

**claim 响应**（`chunks[]` 的 granted 项，pow 时多一把 `task` 键；`x_hex`/`y_hex` 即该项的
`current_hex`/`end_hex`，与窗口同源）：

```json
{
  "id": 4,
  "current_hex": "0000...c0aa...",
  "end_hex": "0000...c0aa...",
  "task": {
    "task_id": 42,
    "x_hex": "0000...c0aa...",
    "y_hex": "0000...c0aa...",
    "proof_hash160s": ["7394...", "…", "…", "…", "…", "…"]
  }
}
```

**窗口冻结**：有 active task 的 chunk，其窗口钉死在认领快照 `[x,y)`——
- **heartbeat**（§6）：忽略 `current_hex`/`end_hex` 的 UPDATE，只刷 `heartbeat_at` 续租
  （防自报挪窗跳过 proof）+ solved 广播照常；`proofs_done` 照收，但只进 UI 遥测
  （见 §21.5）；
- **done**（§7）：**409**（自报"扫完"不授信）——收敛只能 `POST /api/pow`；
- **release**（§9）：按**弃整窗**处理——忽略 park 字段（行本就在 `[x,y)` 无需复位）、
  status→pending、删 lease、task→`cancelled` = "放弃整窗，别的 worker 带全新 task 从头扫"，
  **无部分 credit**。

**task 生命周期与取消点**（`claim_tasks.status`: `active` → `verified` | `cancelled`）：
- **收敛成功** = `POST /api/pow` 校验通过 → `verified`（单次收敛，不可重复提交）；
- **取消**（`_cancel_chunk_tasks`，行最终离开 running/pending 再不可验证时作废）：
  release 弃窗、**win**（命中终态化该 chunk，win 优先级最高）、**reclaim**（超时回收 /
  孤儿 / 空 pending 终态化）、**rollback**（撤销到认领前）、**merge_btcpuzzle**（并入区间）、
  **prune**（孤儿清理一并清 finished chunk 的 cancelled/verified 任务行）。

### 21.3 POST `/api/pow` 契约

```sh
curl -X POST http://{hub_ip}:42069/api/pow \
  -H 'Content-Type: application/json' \
  -d '{"worker_id": "<pubkey>", "task_id": 42, "chunk_id": 4,
       "hashed_proof_key": "9f86d081884c7d65…"}'
```

**请求体**（`PowRequest`，`routes.py`；自动被 §20 v2 信封保护——POST /api/* 且 ≠ /api/auth）：

| 字段 | 类型 | 必填 | 约束 |
|---|---|---|---|
| `worker_id` | string | ✓ | 该 task 的已登记 pubkey（npub / 64-hex 同认）；必须是 `claim_tasks.worker_id` 本人 |
| `task_id` | int | ✓ | claim grant 的 `task.task_id`（≥1） |
| `chunk_id` | int | ✓ | 该任务认领的 chunk（与 task 交叉校验，防错配） |
| `hashed_proof_key` | string | ✓ | 恰好 64 位 hex：`SHA256(升序 32B-BE concat of proof keys)` 小写 |

**200**：

```json
{ "ok": true, "task_id": 42, "chunk_id": 4, "keys_scanned": 2199023255552, "solved": false }
```

校验链与状态码（`PuzzleService.verify_pow`，任一失败抛 `LeaseError` → HTTP 400/404/409，
task 状态不变可重试的只有 400）：

| 状态码 | 触发 | 说明 |
|---|---|---|
| **404** | task 不存在 | `{"detail": "pow task {id} 不存在"}`；紧急总闸关时 `/api/pow` 同样 404 |
| **409** | task 非 `active` | 已 verified / cancelled——单次收敛，不可重复提交 |
| **409** | `worker_id` 非合法 pubkey / ≠ task.worker_id | pow 只对已登记 client 发任务，归属不符拒收 |
| **409** | task.chunk_id ≠ 路径 chunk_id | 任务与提交的 chunk 不符 |
| **409** | chunk 无 lease / lease 已不属于提交者 / 非 running | 任务随认领生命周期走；lease 被 reclaim/merge/release 掉了即失效 |
| **400** | `hashed_proof_key` ≠ `expected_digest` | 未扫过全部 proof 位置——全窗 digest 无部分 credit，task 保持 active，租约内可重扫后重试 |

**收敛成功副作用**：按 **task 存下的窗口 `[x,y)`** 终态化（不读 chunk 行 current——窗口冻结
语义，用 task 快照天然防任何并发挪动造成错位）→ `chunks` current=end=y、status=finished、
`meta.completed_chunks+1`、删 lease、出小池、task→`verified`+`verified_at`。随后 routes 层
`direction.remove(chunk_id)` + `clients.record_verified`。

### 21.4 记账：verified 口径

`verify_pow` 返回 `keys_scanned = y−x`；`routes.py` 把它交给 `client_store.record_verified`
（hub.db）→ `clients.total_keys += y−x`、刷 `last_work_at`/`updated_at`。**进了 pow 模式的
client**（`clients.pow_mode=1`，首次成功挂上 task 时置位、粘性）停用 heartbeat 的 keys 弱
累计（`clients.mark_work` 只刷活跃）——`total_keys` 唯一来源 = 逐窗 verified 的 `y−x`，
无双计。**没进过 pow 的 client**（包括 pow 默认开启但一直走普通 claim 的）弱累计逐字节
不变——pow 是客户端的选择，不是全局的记账改名。模式粘性是为了防双计：从 verified 切回
弱累计时 `last_keys` 基线跨模式无法安全重算，会把已 verified 的 keys 再按自报加一遍。

> **跨库非原子**：verify 终态化在工作库、`record_verified` 在 hub.db——与现有
> done+`mark_work` 同款可接受限制（两库各自单写者 + WAL，忙点窗口极小）。幂等由
> "task 单次 active→verified"保证，同窗不会重复记账。

实现：纯逻辑 `backend/app/powproof.py`（可脱 ASGI 单测，coincurve 生成 proof 公钥）、
`claim_tasks` 表 DDL `backend/app/db.py` / `scripts/schema.py`（HUB_OWN_SQL 双镜像）、
强制路径与校验 `backend/app/puzzle.py`、端点 `backend/app/routes.py`、开关 `backend/app/config.py`。

### 21.5 进度显示（UI 遥测，不授信）

pow 窗口的 `current`/`end` 被冻结在认领快照上，`/api/status` 的 `progress_pct`
（`(current−start)/width`）在整个扫描期间恒为 0，接近完成时直接跳到 100% 并离场。
为了在 hub 页面上看到真实进度，客户端会把"已命中几个 proof"作为**纯遥测**上报：

| 项 | 位置 | 说明 |
|---|---|---|
| 上报 | `POST /api/chunks/{id}/heartbeat` 的 `proofs_done` | 客户端每命中一个新 proof 立即发一次（不等 30s），同时续租 |
| 缓存 | `backend/app/metrics.py::update_proofs` | 按 `chunk_id` 存内存；只增不减；重领时 claim 调 `reset_proofs` 清上一轮；status 调 `prune_proofs` 清已离场 chunk |
| 展示 | `/api/status` 的 `chunks[].pow` | `{task_id, total, done}`；`total` = `claim_tasks.proof_hash160s` 数组长度，`done` = 自报值截到 `total` |
| 前端 | `frontend/src/components/Client.vue` | pow chunk 不画位置条，改画 `pow#<task_id>` + 分段条 + `k/N` |

**边界**（与 §21.3/§21.4 一致）：

- `proofs_done` **不可验证**——hub 只存 proof 的 hash160，无法从 k 反推客户端真的扫过哪些 key；
  它**绝不**触发终态化、记账或部分 credit。窗口完成与否仍只由 `/api/pow` 的 `expected_digest`
  决定。
- 旧客户端不带该字段 → `done` 恒为 0，UI 只显示 `0/N`；旧 hub 不认识该字段 → 按普通心跳
  处理（续租 + keys/rate），行为不退化。
- 紧急总闸 `[pow] enabled=false` 时 `_active_task` 视为无任务，status 不再输出 `pow`；
  窗口解冻后前端回到位置进度条。

---

## 22. 命中扫币：`[btc] vault`（`backend/app/sweep.py`）

**命中之后还有一步必须尽快做**：puzzle 地址的私钥一旦被解出，全网任何人都能扫走那笔
奖金。从"命中"到"广播"之间的窗口期直接决定奖金是否真的到手。所以 `/api/win` 在首次
真正 solved 的收敛点上落一份 key 文件（§8 第 4 步），由**独立常驻的 watchdog 进程**
盯 `data/` 接手，把余额扫到 `[btc] vault`（§8 第 7 步）。

**这不是一个 HTTP 端点**——没有请求体、没有响应，也没有 hub 内的后台线程：扫币执行在
`python3 -m app.watchdog` 里（理由见 `docs/admin.md`：广播 + 落记录不能被 hub 重启打断）。
客户端无需任何改动。

### 22.1 链路

```
命中私钥 ──parse_privkey──▶ 32B secret ──derive_candidates──▶ [P2PKH(压缩), P2PKH(未压缩)]
                                                                      │
                                            必须有一个 == meta.target ─┘   ← 硬闸 1
                                                                      ▼
                        vault ──address_to_script──▶ 收款 scriptPubKey   ← 硬闸 2
                                                                      ▼
        GET /address/{谜题地址}/utxo ──▶ 总额 ──▶ GET /fee-estimates ──▶ 费率
                                                                      ▼
             本地构造 + 签名 legacy P2PKH 全额转账（无找零）──▶ 落记录 ──▶ POST /tx
```

`[btc] vault` **非空即开启**，没有单独的 `enabled` 开关；留空则整个功能短路，watchdog
不扫、也不留任何记录文件。

### 22.2 安全闸（主网转账不可逆，这是本设计的重点）

| 闸 | 触发 | 结局 |
|---|---|---|
| **派生地址必须 == `meta.target`** | 派生不出目标地址（私钥/格式不对） | `key-mismatch`，**绝不广播**，日志打出派生地址与 target 对照 |
| vault 合法性 | checksum 错 / 非主网 hrp / 未知版本 | `bad-vault`，不广播 |
| vault ≠ 谜题地址 | 配成同一个地址（会把币转回原处白烧手续费） | `bad-vault`，不广播 |
| 余额 | 地址上无 UTXO | `no-funds`，不广播 |
| 输入已被花掉 | 广播时上游答 `bad-txns-inputs-missingorspent` | `inputs-spent`，**不要重试**（别人抢走了 / 我们那笔已确认），拿 `txid` 去查 |
| dust | 总额 − 手续费 < 目标脚本的 dust 阈值（P2PKH 546 / P2SH 540 / P2WPKH 294 / P2WSH·P2TR 330） | `dust`，不广播 |
| **边际成本**（闸 5） | 面额 ≤ `148 vB × fee_rate`（当前配置 ⇒ 14,800 sat）的 UTXO 搬了倒贴；全部 UTXO 都低于门槛 | 单个跳过、记入 `skipped_*`；**一个都不剩**时 `below-min`，不广播 |
| 输入数上限（闸 5） | 可搬输入 > 675（标准交易上限 100 kvB = `MAX_STANDARD_TX_WEIGHT` 400,000 WU）| 按面额降序**截断**到 675 后照常广播，截掉的记入 `skipped_*` |
| 演练 | `[btc] sweep_dry_run=true` 或 CLI `--dry-run` | `dry-run`：走完全链路并落记录，**不广播**，打印原始交易 |

第 1 条是整套设计里最重要的一道闸：私钥格式（hex/WIF、压缩/未压缩）的歧义在这里被彻底
消解——**只有真正派生出 `meta.target` 的那把私钥才会往下走**，绝不靠猜。校验口径是
**target 地址串**而非 `meta.hash160`（该列在 71.db 等库中为 NULL）。

**闸 5（边际成本过滤）的门槛为什么只能取经济值**：私钥一旦解出就不是秘密，**留在谜题
地址上的 UTXO 不是"保留"，是送给任何拿到私钥的人**。所以只有"搬不动"才值得放弃。
门槛 = 每多花一个 P2PKH 输入的边际手续费 = `P2PKH_INPUT_VSIZE_MAX(148 vB) × fee_rate`
（当前 `min_fee_rate=100` ⇒ 14,800 sat）。**逐输入判断就是最优解**，不是启发式：净收益
= Σ(vᵢ) − c·k − 固定开销，c 对每个输入是常数、固定开销不随输入数变，故"收所有 vᵢ > c
的输入"恰好最大化净输出——不存在"攒够一批才划算"的摊薄效应（若费率是 20 sat/vB、门槛
2,960，则 600 笔各 3000 sat 应全部保留，每笔净 +40 sat）。反例说明口径为什么不能拍脑袋：门槛若定成固定的
0.001 BTC = 100,000 sat，等于 break-even 费率 675 sat/vB——**正好落在 `[100, 1000]`
区间内部**，于是高低两头都错：`R=100` 时该搬的 14,801–100,000 sat 被白扔，`R` 逼近
1000 时 100,001–148,000 sat 又会被亏着搬。**门槛必须跟着 `fee_rate` 走**，不能拍一个
固定金额。

输入数上限 675 也是硬需求而非洁癖：`estimate_vsize` 按 148 B/输入线性外推，676 个输入
实测 100,091 vB / 400,364 WU，**越过标准交易上限（100 kvB = `MAX_STANDARD_TX_WEIGHT`
400,000 WU，legacy 下二者是同一道线）⇒ 全网按标准性拒收，进不了 mempool 就永远到不了
矿工手里**。所以超限时按面额降序截断（抢跑窗口里"发出去一部分"远好过"发不出去"），
而不是拒绝广播。

> 卡住这笔交易的是**标准性**，不是区块权重上限（4,000,000 WU）——400,364 WU 才到后者的
> 10%，那道线要 ~27,000 个输入才碰得到。区分开有用：区块上限是"矿工也塞不进块"，
> 标准性是"没人替我们转发"，两者都不能靠加手续费解决，但只有前者会让"直接提交给矿池"
> 也失效。这里两者都不必赌——把输入数压回 675 以内即可。

### 22.3 结果状态与记录文件

`sweep()` 返回 `{"status": ...}`，取值：`disabled`（vault 未配）/ `no-key` /
`key-parse-error` / `key-mismatch` / `bad-vault` / `no-funds` / `below-min` / `dust` /
`dry-run` / `broadcast`（带 `txid`）/ `error` / `inputs-spent`。

**`below-min` 与 `no-funds` 严格区分**：前者是"币还在地址上、只是一笔都不值得搬"（面额
全 ≤ 边际手续费），后者是"地址上压根没有 UTXO"。CLI 对 `no-funds` 的提示是"若此前广播过，
这通常意味着已扫走——先确认再重扫"，把它用在"币还在"的场景上会把人带沟里，所以两者
必须是两个 status，退出码也不同（`no-funds` 为 0，`below-min` 为 1）。

**`inputs-spent` 刻意不并入 `error`**：别的失败（超时、429、断网）默认处置是"重试看看"，
这一类**重试必然再撞一次**——上游说输入的 UTXO 已经没了（实测正文
`bad-txns-inputs-missingorspent`，见 §22.5），意味着要么别人先扫走了这笔奖金，要么我们
先前发出的那笔已经确认（钱其实到手了）。两者只能靠记录里的 `txid` 去区块浏览器判定，
故它单独立一个 status，让运维扫一眼就知道该去查而不是再跑一遍。

**除 `disabled` 外每种结局都落一条记录**：`backend/data/{puzzle_number}_{YYYYmmdd_HHMMSS}[_n]_sweep.txt`
（`O_CREAT|O_EXCL`、权限 `0600`、同秒撞名退到 `_2`/`_3`…；与 win 的 key 文件同目录同风格，
**不落库、不加列**）。内容含 status / 地址 / vault / UTXO 数 / 总额 / 手续费 / 费率 /
vsize / 输出额 / txid / raw_hex。命中后运维要能回放"当时到底发生了什么"，而"因为私钥
没带所以没扫成"正是最需要留下痕迹的那一类。

**`utxo_count` / `total_sats` 指的是"这一笔实际搬的"那一批，不是地址余额**：被闸 5 跳过
的零头单列在 `skipped_count` / `skipped_sats`，生效门槛记在 `min_utxo_sats`。这条约定是
必需的——**扫完之后地址上还有余额是正常现象**，事后拿区块链浏览器看到余额非 0 时，
记录文件必须能一眼解释清楚差额去哪了（要么倒贴不值得搬、要么被输入数上限截断）。

`txid` / `raw_hex` 在**交易构造出来之后就写进结果**（不只是 `dry-run` 分支）——广播是
"结果未知"的那一步，`error` 记录里带上它们，运维才有得查、有得重发，见 §22.5。
记录里的 `fee_rate_raw` 是**未加价的估算原值**，`fee_rate` 是实际成交费率（= 手续费 /
实际 vsize），两者加上 `fee_margin` 就能回推出"当时估算多少、为什么付了这个数"。

**估算值要手动加价才算数**（`fee_margin`，默认 1.5）。`/fee-estimates` 给的是**点估计**：
按当下 mempool 投影出来的那条线，不是承诺——从估算到落块之间它还会漂（新交易涌入、块来得
比预期慢）。而这笔交易**发出之后换不掉**（§22.5），所以按估算原值出发等于把整笔奖金押在
"估算恰好在落块那一刻仍然成立"上。加价**发生在钳制之前**，于是它只在估算真的高（拥堵）时
起作用：空闲网络 `1.004 × 1.5 = 1.5` 仍被下限抬到 100（**不会架空下限**），而拥堵时估算
300 会付 450 而不是刚好压线 300。实测两个端点（2026-09-11）：blockstream 1 块档 `1.004`、
mempool.space 1 块档 `1.479` sat/vB——空闲市场里下限才是决定性的那个数。

### 22.4 费率

`GET /fee-estimates` 取「`[btc] fee_target_blocks`（默认 1）个块内确认」那一档（取「≥ N 的
最小档」，表里没有更大的档就取最大档），**先乘 `[btc] fee_margin`（默认 1.5）手动加价**，
再钳到 `[min_fee_rate, max_fee_rate]`（默认 `[100, 1000]` sat/vB）：**下限就是"防卡住"的唯一防线**
（理由见 §22.5：这笔交易不能加价替换也不能 CPFP，估低了只能等确认或等被驱逐；而在 full-RBF
默认开启的今天，"卡住"约等于给对手让出一个能直接抢走奖金的窗口）。`fee_target_blocks=1`
是因为这是一场抢跑——私钥一解出就已经是公开信息，要的是**下一块**，不是"两块内也行"。
上限防极端拥堵时估出天价，但它**本身也是一个"估低"来源**——估算超过 1000 时会以 1000 出发
而可能卡住，而那一笔已经换不掉了；1000 sat/vB × ~0.5 kV ≈ 0.005 BTC ≈ 7.1 BTC 奖金的
0.07%，所以真遇到长期拥堵就该把这个上限抬上去（改完重启 watchdog，只影响下一笔）。

vsize 按 **148 字节/输入**（P2PKH 输入上限）保守估算，**不做"签名后实测再重签"的收敛
循环**——改输出金额会改 sighash、进而可能改签名长度，迭代不一定收敛；少收几 sat 在抢跑
场景里无害。低 S 归一化保证 s ≤ 32 字节、r ≤ 33 字节 ⇒ DER ≤ 71 字节，故实际尺寸恒 ≤
估算（`scripts/test_sweep.py` 用随机 200 私钥 × 1–3 输入锁死这条不变式）。

### 22.5 广播幂等、txid 与"结果未知"

`POST /tx` 依次尝试 `[btc] api_bases` 的每个端点。同一笔原始交易重复提交是**幂等**的
（txid 相同），所以第一个端点超时后换一个再发不会产生重复支付——这正好覆盖"请求超时但
交易其实已进 mempool"的不确定性。签名是确定性的（RFC6979），同输入重算出的交易逐字节
相同，这是幂等性的前提。

**"已经见过这笔交易"算广播成功。** 幂等只保证了不重复支付，**没保证结果被记对**：重复
提交时 Esplora 返回的不是 200 而是 4xx（`txn-already-in-mempool` / `Transaction already
in block chain`）。若照直判成失败，一笔**已经成功**的扫币会被记成 `error`——恰恰是命中
那一刻最坏的误导。故 `broadcast()` 识别这些正文（`_ALREADY_KNOWN_MARKERS`）并返回 txid。
特征串取得具体、命中时把上游正文原文写进日志，因为误判方向不对称：漏判会被运维查到并
纠正，误判（把真失败记成成功）会让人以为钱已转走。

**txid 本地可算，是所有"结果未知"分支的抓手。** 本模块产出的交易全是 legacy（无
segwit），故 `txid = 双 SHA-256(raw) 再反转`（`bitcoin.txid_from_raw`，用真实主网上链交易
block 170 钉死口径）。**交易一旦构造出来，`txid` 与 `raw_hex` 就先落进结果、不等广播
返回**——于是广播超时 / 上游报错 / 进程被打断时，记录文件里都有：查这个 txid 就知道那笔
交易到底上没上链，`raw_hex` 还能原样手工重播。只在 `dry-run` 分支记录原始交易是不够的。

**`sequence = 0xffffffff`（终局），刻意不 signal BIP125 RBF。** 直觉上想用 `0xfffffffd`
留个"卡住时加价重发"的逃生口——**那是错的**：谜题地址的私钥一旦解出就**可能已经不在我们
手里**（btcpuzzle 的奖金模型就是"解出即公开、全网抢扫"，本功能存在的理由正是这个）。只要
别人也有那把私钥，RBF 信号就等于把我们**已经发出的**扫币交易明示成可替换的：对方看见
mempool 里这笔，构造一笔同输入、更高手续费、收款人是自己的交易即可顶掉它，7.1 BTC 直接
改道。所以**绝不主动留这个口子**。

⚠️ **但不要把"不 signal"当成防线——它只挡住了我们自己**。Bitcoin Core ≥ 28.0（2024-10）
起 `mempoolfullrbf` **默认开启**，同输入、更高费率的冲突交易**无论原交易有没有 signal 都会
被接受**（替换规则：绝对手续费更高 + 费率更高 + 至少高 1 sat/vB）。也就是说：
- "不 signal RBF 的交易进了 mempool 谁也顶不掉"（Core 以 `txn-mempool-conflict` 拒收）
  只对 **Core < 28 / 关闭 full-RBF 的节点**成立，**不再是可依赖的性质**；
- **"卡住 ≠ 丢"也不再成立**——一笔卡在 mempool 里的扫币同样可被对手加价顶掉，而对手愿意
  为 7.1 BTC 付任何费率。**卡住 ≈ 给对手让出一个可以直接抢走奖金的窗口。**

结论因此更硬：**唯一真正的防线是抢进下一块**，即 §22.8 的 `min_fee_rate` 一次付够、且
`fee_target_blocks=1`。不 signal 只是"不主动把口子开大"，不是保险。代价见 §22.6。

### 22.6 手工补扫（运维重试的关键路径）

自动扫失败（半夜断网、API 429、费率太低迟迟不确认）时必须能手动重来：

```sh
cd backend
# 从 win 落的 key 文件补扫（target 自动读工作库 meta.target）
python3 -m app.sweep --key-file data/71_20260911_030000_key.txt
# 直接给私钥（64-hex 可带 0x，或主网 WIF）
python3 -m app.sweep --key 0x0000...c0aa
# 真命中前先演练：走完整链路但不广播，打印将发出的原始交易
python3 -m app.sweep --key-file data/71_..._key.txt --dry-run
# 应急：忽略边际成本过滤，连倒贴的零头一起搬（只影响本次运行）
python3 -m app.sweep --key-file data/71_..._key.txt --sweep-all
```

`--puzzle` 可省略（取工作库当前值）；若显式给出且与工作库 `meta.puzzle_number` 不符则
报错退出——防止拿错库扫错地址。

**补扫留在地址上的零头**：闸 5 跳过的 UTXO 不会被自动搬走，可以事后重跑同一条 CLI
命令——那时地址上只剩这些零头，若 mempool 空闲、`fee_rate` 落到 1 sat/vB，边际成本降到
148 sat，连 546 sat 的粉尘都变得值得搬（`below-min` 的 CLI 提示会指这条路）。这也是
"门槛取经济值"能成立的前提：丢掉的东西本来就是当下搬不动的，而不是被一刀切放弃的。

自动扫那把的交易签名是确定性的，**同一批 UTXO + 同一手续费 ⇒ 逐字节同一笔交易**（同
txid）。所以：

- **记录文件里有没有 txid，先看那里**。`error` 不等于"没发出去"——广播可能已上链只是
  上游没回 200。拿记录里的 txid 查浏览器是最快的判定；`raw_hex` 也能原样重播。
- **卡在 mempool（费率太低）——协议内的路都断了，但还有一条协议外的**。交易刻意不 signal
  RBF（§22.5），改费率重扫得到的是对同一批 UTXO 的**冲突**交易，会被节点以
  `txn-mempool-conflict` 拒收；这笔又没有找零输出（唯一输出是 vault 的，不是我们的），
  **CPFP 也不可用**。同费率重扫则是逐字节相同的那笔（同金额同手续费 ⇒ 同 txid），什么也
  改不了。剩下的三条路，按优先级：
  1. **等它被确认**：费率只要不低于当时的打包线，下一波拥堵缓解就会进块；约两周无望则被
     驱逐出 mempool（UTXO 回到未花状态，那时才能按更高费率重扫出一笔**不同**的交易）。
  2. **付钱给矿工/矿池按 txid 加速**：矿池可以把指定 txid 直接排进自己的块模板，**不看
     mempool 排队**。这条路**恰恰因为交易不可改而成立**——要加速就得原样打包这笔，收款人
     只能是 vault，谁也没法借加速改道（这正是 RBF 做不到的：RBF 的口子谁都能用，加速的口子
     只有愿意为这个 txid 付钱的人才能发起）。这类服务鱼龙混杂，**加速只需要 txid，任何索要
     私钥的都是骗子**；7.1 BTC 这个量级，正路是直接联系大矿池而不是投一个陌生网站。
  3. **接受晚到**：钱不会丢也不会改道（§22.5），只是慢。
  **所以正确做法仍然是命中之前就把 `min_fee_rate` 定得够高**：7.1 BTC 的奖金上，100 sat/vB
  按 ~0.9 kV（6 输入）算约 0.00093 BTC，占 0.013%——用这点钱换"落块即确认"，比留一个会让
  奖金改道的加价口子划算得多。
- **重试前先看 UTXO**：CLI 在 `no-funds` 时会提示"若此前广播过，这通常意味着已扫走——
  先用 txid 在区块浏览器确认再决定是否重扫"。对同一批已被花掉的 UTXO 重复构造交易，
  两次都成功会产生冲突交易（不丢币，但很乱）。

### 22.7 谁能触发

只有会在 win 请求里带 `private_key` 的客户端才会触发自动扫币。**成功的和失败的请求
都算**（见下），当前两个：

- **WebX 前端**：一直带。
- **Rust luckfind**（2026-09-13 起）：**只在 auth 轨带**——`identity.json` 在时 win 请求体
  会被 v2 信封密封，`private_key` 随内层明文一并上行（`remote.rs` 的 `HubClient::win_body`，
  判据与 `sealed_body` 同一个开关）。**匿名昵称轨一律不带**：那条轨的 body 是明文 HTTP，
  私钥绝不明文过 LAN → hub 收到 `no-key`，只能由运维补交私钥后走 §22.6 的 CLI 手工扫。

> 这个取舍是刻意的：命中到广播的窗口期直接决定钱是否到手（§22 开头），auth 轨的密封
> 已经给了私钥一条加密信道，就没有理由再让运维在事后手工追赶。

**并发输家也算**（2026-09-13）：auth 轨的请求若撞上 409（已被抢先 solved / chunk 归了
别人）或 404（chunk 已无 lease），hub **照样**落 key 文件、watchdog 自然接手扫币（§8
末段）——因为对手可能正是匿名昵称轨的赢家、根本没带私钥，输家这把是全场唯一一份。同一个
puzzle 至多一份 key 文件，所以重复上报不会反复扫。

### 22.8 配置

| 键（`[btc]`） | env | 默认 | 说明 |
|---|---|---|---|
| `vault` | `LANHUB_BTC_VAULT` | `""` | 收款地址。**非空即开启**；留空 = 功能关闭 |
| `api_bases` | `LANHUB_BTC_API_BASES` | `https://blockstream.info/api,https://mempool.space/api` | Esplora 端点，按序 failover。逗号分隔或 TOML 数组 |
| `fee_target_blocks` | `LANHUB_BTC_FEE_TARGET_BLOCKS` | `1` | 目标确认块数（抢跑 ⇒ 下一块） |
| `min_fee_rate` / `max_fee_rate` | `LANHUB_BTC_MIN_FEE_RATE` / `..._MAX_...` | `100` / `1000` | 费率钳制区间（sat/vB）；下限是防卡住的唯一防线（§22.5） |
| `fee_margin` | `LANHUB_BTC_FEE_MARGIN` | `1.5` | 估算值的手动加价系数，**先加价再钳制**（§22.4） |
| `sweep_timeout` | `LANHUB_BTC_SWEEP_TIMEOUT` | `20` | 单次 HTTP 超时（秒） |
| `sweep_dry_run` | `LANHUB_BTC_SWEEP_DRY_RUN` | `false` | 演练开关：全链路但不广播 |
| `skip_unprofitable_utxos` | `LANHUB_BTC_SKIP_UNPROFITABLE` | `true` | 闸 5：面额 ≤ `148 × fee_rate` 的 UTXO 跳过不搬（CLI `--sweep-all` 可对单次运行关掉）。见 §22.2 |

实现：纯原语 `backend/app/bitcoin.py`（base58check / bech32·bech32m / WIF / hash160 /
地址派生 / legacy P2PKH 交易构造与签名；**零 hub 依赖**，可脱 ASGI 单测）、编排
`backend/app/sweep.py`、执行与去重 `backend/app/watchdog.py`（盯 `data/` 的 key 文件，
秒级接手；去重靠既有 `_sweep.txt` 结论性 status，重启不重扫）、提醒
`backend/app/alerts.py`（`sweep_not_moved`：钱没搬走时用不同音色抢占响铃，见 §8 末段与
§22.3）、配置 `backend/app/config.py`、`/api/win` 侧只负责落 key 文件
（`backend/app/routes.py`）、测试 `backend/scripts/test_sweep.py`（离线，209 项，不联网
不广播）与 `backend/scripts/test_watchdog.py`（60 项，扫币接线与去重）。

---

## 23. GET `/api/coverage`（覆盖密度统计，只读，前端 Home 页用）

回答「**已完成的 keys 都集中在什么位置 / 覆盖到底均不均匀**」——进度条（§3 的
`summary.finished_keys`）只回答"完成了多少"，这个端点回答"完成在哪"。

**不是覆盖率图**：puzzle 71 有 2^70 个 key，已扫总量才 2^48.8 量级（0.00004%），任何
"一格 = 一段固定数量 key"的栅格在任何分辨率下都是全黑（4096² 时每格仍有 2^46 个 key）。
所以这里比的是**分布**：把 keyspace 等分成 `bins` 个桶，逐桶算已完成 keys 与均匀期望
之比。

```sh
curl 'http://{hub_ip}:42069/api/coverage'          # bins 取 [ui] coverage_bins（默认 512）
curl 'http://{hub_ip}:42069/api/coverage?bins=128' # 显式指定（越界钳到 [16, 4096]）
```

**200**：

```json
{
  "bins": 512,
  "range_start": "0x0000…004000000000000000",
  "range_end":   "0x0000…008000000000000000",
  "ratios": [3.9414, 1.9151, …],
  "counts": [213, 198, …],
  "stats": {
    "done_segments": 102669,
    "done_keys": "496901568483095",
    "keyspace": "1180591620717411303424",
    "done_pct": 4.2089e-05,
    "bin_keys_log2": 61.0,
    "seg_mean": 200.525390625,
    "seg_sigma_pct": 7.0618,
    "seg_obs_sigma_pct": 22.5922,
    "overdispersion": 3.1992,
    "chi2": 5240.3023,
    "df": 511,
    "p": 0.0,
    "ratio_min": 0.5430,
    "ratio_max": 3.9414,
    "ratio_sigma_pct": 44.5263
  }
}
```

### 语义

`done` 不是库里的字段，而是补集（同 `scripts/coverage.py`）：

```
done = [range_start, range_end) \ ∪ [current, end)     （对全部 chunks）
```

所以一次全表扫即可，**不加表、不加列**（`chunks`/`meta` 与 luckfind 逐字节一致，
`chunk_claims`/`worker_leases` 都不参与）。`bins` 个等宽桶，逐桶：

- `ratios[i]` = 桶内已完成 keys ÷ 均匀期望（= `total × 桶宽 / K`）。**均匀随机地拆/扫
  ⇒ 全部 ≈ 1**（一条平线）；某桶 > 1 = 那段扫得比平均密（成团），< 1 = 相对空洞。
  出参裁到 4 位小数。注意比值按桶宽加权后均值恒为 1（用的是总 keys 归一），所以
  "大多数桶略小于 1、少数桶远大于 1"是右偏分布的正常长相，不是 Bug。
- `counts[i]` = **起点**落在桶内的已完成段数（跨桶的段在 keys 上按真实重叠切分累加，
  段计数则只归起点桶）。
- `stats.overdispersion` = 实测段数比值的 σ ÷ 纯随机（泊松）下的 σ = 1/√mean。
  **≈1 = 完全均匀，越大 = 越成团**。
- `stats.chi2` / `df` / `p` = 段数 vs 均匀期望的 χ² 检验（上尾概率用 Wilson–Hilferty
  近似算，免 scipy 依赖）。`p > 0.01` = 与均匀分布无显著差异。
- `ratio_min` / `ratio_max` / `ratio_sigma_pct` = 逐桶 keys 比值的区间与相对 σ。

大整数（`done_keys` / `keyspace`）一律出**十进制字符串**（2^70 远超 JS 的 2^53 安全
整数，给 int 前端会静默丢精度）——与 §3 `summary` 同约定。

> **判读时留意**：这里的"均匀"基准是**均匀随机的切点**。而 chunk 边界并不全由随机切点
> 产生——普通块（宽度 < `reclaim.base_width_random`）是从 end 侧按客户端能力值切、超大
> 块才是随机位置切（见 §5 领取语义）。所以 `p` 很小**不等于**"随机性坏了"，它说明的是
> "完成度在 keyspace 上不均匀"。挑选器自身的历史坑（id 空间被 prune 掏空后挑选成团，
> 2026-10-01 先改为按行均匀；2026-10-22 再改为按 keyspace 加权，见 §5）。

### 成本

**不缓存、每次请求现算**（前端只在挂载/刷新时拉一次，不需要自动更新）：

| 库规模 | 耗时 |
|---|---|
| 当前生产库 10 万行 | ~0.16s（实测 0.19s 全量 + HTTP 0.23s） |
| MAX_CHUNKS 量级（千万行） | 线性涨到数十秒 |

同步端点跑在 FastAPI 线程池里，慢只会慢它自己、不挡别的请求。前端 `CoveragePanel.vue`
**刻意不接 5s 轮询**（`PuzzleStatus.vue` 的 `POLL_MS`）——跟轮询是白烧 CPU。

### 实现

- 计算：`backend/app/coverage.py`（`done_segments` 补集 → `bin_density` 分桶 →
  `_ratio_stats` 泊松/χ²）。与离线 CLI `scripts/coverage.py` 的 `density` 模式**同源**，
  两份实现的分桶与检验口径必须一致，改一处记得改另一处（`test_coverage.py` 里有逐桶对拍）。
- 配置：`[ui] coverage_bins`（env `LANHUB_COVERAGE_BINS`，默认 512）——桶越多柱子越细，
  但每桶段数越少、χ² 越吃噪声（10 万 chunk 下 512 桶每桶均值 ~200 段够用，4096 桶跌到
  ~25 段）。
- 测试：`backend/scripts/test_coverage.py`（离线内存库，51 项：几何能手算的用例 +
  不变量 + 与 CLI 对拍）。
- 前端：`frontend/src/components/CoveragePanel.vue`（canvas 画 512 根柱子，灰虚线 =
  1.0 期望线；颜色从 CSS tokens 现读，亮/暗主题都跟着走）。

---

## 24. 管理端：`/api/auth-admin` + `/api/admin/*`（2026-09）

Hub 的**管理通道**：一个 `/admin` 页面、重启端点、全局终止开关，以及它们的凭证机制。
设计动机、威胁模型与 watchdog 运维手册见 [`docs/admin.md`](admin.md)——本节只定契约。

### 24.1 凭证：两层哈希

```
浏览器  SHA-512(管理密码明文)  ──HTTP──▶  hub  ──▶  与 data/admin.json 里的 aph 比对
                                                     aph = scrypt(SHA-512(密码))
```

**第一层（浏览器侧）不是密码哈希，是令牌铸币**：它发出去之后**它就是凭证本身**，
谁抓到谁能原样重放。所以这一层用什么都无所谓（换成 PBKDF2 也是同一个字符串过网），
它只保证明文密码不裸奔、不进访问日志。用 `@noble/hashes` 的纯 JS `sha512` 而不是
`crypto.subtle`：后者只在 secure context（https/localhost）存在，而管理页常是从另一台
PC 经 `http://<lan-ip>:42069/admin` 打开的，那里 `crypto.subtle` 是 `undefined`。

**第二层（服务端 `aph`）是真正的密码哈希**，因为第一层是公开、可离线重算的：拿到
`data/admin.json` 的人可以对每个候选密码算 `F(SHA-512(guess))` 比对。
`F` = **scrypt**（`hashlib.scrypt`，stdlib）：`n=2^15, r=8, p=1, dklen=32`，每次猜测
~30–60ms + 32 MiB。⚠️ `maxmem` 必须显式抬到 64 MiB——默认 32 MiB 正好卡在 `128*n*r`
边界上会抛 `ValueError`（`adminauth._maxmem`）。

存储自描述串（便于日后调参不破坏旧文件）：

```json
{"aph": "scrypt$n=32768,r=8,p=1$<salt_b64>$<dk_b64>"}
```

参数写 `n=`；解析时 `ln=`（= log2(n)，MCF/passlib 那类的拼法，`ln=15` ≡ `n=32768`）
也认，两者同写且矛盾则按畸形拒掉。`salt`/`dk` 的 base64 **不带 `=` padding 也认**
（别人工具的 ab64 串可直接粘；长度 `% 4 == 1` 这种真不合法的照样拒）。两处都是
**只认不写**：`stash()` 产出的永远是最规范的 `n=` + 带 padding 写法。

放在 **`backend/data/admin.json`**（`[admin] admin_file`，env `LANHUB_ADMIN_FILE`），
**gitignored、0600**——`backend/config.toml` 被 git 跟踪，哈希写进去会跟着推送。
env `LANHUB_APH` 可直给（测试用），优先于文件。**文件不存在或 `aph` 为空 = 管理功能
整体关闭**，所有管理端点 503（同 `[btc] vault` 的"非空即开启"惯例）。

设密码 / 自检：

```bash
cd backend && .venv/bin/python -m app.adminauth set     # getpass 两次确认 → 写 0600
cd backend && .venv/bin/python -m app.adminauth check    # "我粘贴对了吗"
```

`set` 与浏览器走**同一个**第一层函数（`adminauth.client_hash`），所以两边算出的值
必然一致。

### 24.2 `POST /api/auth-admin`

```
请求  {"hash": "<128 位小写 hex = SHA-512(密码)>", "pubkey"?: "<64-hex 或 npub1…>"}
200   {"ok": true, "expires_in": 1800}
      {"ok": true, "expires_in": 1800, "pubkey": "<归一化公钥>", "auth": {…v1 ECIES 信封…}}
      Set-Cookie: lanhub_admin=<hash>; Path=/; Max-Age=1800; SameSite=Strict
400   {"detail": "身份公钥非法…" / "身份公钥形态合法但不在 secp256k1 曲线上…"}
401   {"detail": "管理密码错误"}
429   {"detail": "登录失败次数过多，请 N 秒后再试"}   + Retry-After: N
503   {"detail": "管理功能未启用（缺 data/admin.json）"}
```

- **可选 `pubkey`**：管理页在输密码时当场生成一把内存 secp256k1 密钥，把公钥一起发来。
  校验通过就登记成**存活的管理员临时身份**（TTL 同 cookie = 1800s），并多回 `pubkey` +
  `auth`（v1 ECIES 信封，内含 `{hub_pubkey, server_time}`，只有持对应内存私钥者解得开，
  供浏览器 TOFU）。此后 `/api/admin/migrate*` 的 v2 信封只认这份登记表；刷新页面丢了
  内存私钥 = 迁移功能对该浏览器关闭（等同密码失效）。省略 `pubkey` = 只要 cookie 的
  调用方，迁移功能对它关闭。
- 公钥的形态/曲线校验在**验密码之后**（不把未认证请求变成曲线合法性探针）；不合法回
  **400**，且不回显输入。

- **cookie 不是 `HttpOnly`**：前端要读它回填 `X-Admin-Token`，登录时也是前端自己写的。
  它保护的是一台已经跑着 hub 前端代码的浏览器，不是防 XSS 的边界。
- **不带 `Secure`**：带的话浏览器在 `http://` 下根本不存它，管理页直接不可用。
- **限流是必需品**：明文局域网里这个 hash 就是凭证，不限流 = 无限次猜密码。同 IP
  300s 窗口内 5 次失败 → 冷却 60s → 429；登录成功即清空计数。按 IP 分开，内存态不落库
  （同 `ranges.py` / `metrics.py`），重启清零。
- **`Max-Age` 只是浏览器侧过期**，不是服务端失效：`admin_guard` 每次都重新做一次 scrypt
  比对、答"对/错"，不判凭证年龄。所以改密码 = 立刻作废所有已发出的凭证（这是唯一的
  "注销全部会话"手段）。

### 24.3 凭证的两种携带方式

`admin_guard` **先看 header 再看 cookie**：

| 方式 | 场景 |
|---|---|
| `X-Admin-Token: <hash>` | 前端显式带（dev 走 Vite 代理也稳） |
| `Cookie: lanhub_admin=<hash>` | 浏览器同源自动带 |

两者是同一个第一层 hash。缺凭证/不匹配 → **401**；管理功能未启用 → **503**。

### 24.4 `GET /api/admin/session`

```json
{
  "ok": true,
  "pid": 12345,
  "uptime_s": 812.3,
  "puzzle_number": 71,
  "vault": "bc1q…",
  "terminated": false,
  "termination": null,
  "watchdog": {"running": true, "pid": 12300},
  "sweeping": [71],
  "migrating": [],
  "migrate_identity": {"live": true, "ttl_s": 1800, "registered": 1}
}
```

| 字段 | 说明 |
|---|---|
| `pid` / `uptime_s` | hub 进程 pid 与已运行秒数（进程内 `monotonic`，重启清零） |
| `puzzle_number` | 当前工作库的 puzzle 号；库读不动时 `null`（状态页绝不因读库失败而 500） |
| `vault` | `[btc] vault`；空 = 扫币功能未开启 |
| `terminated` / `termination` | 全局终止是否生效 + 终止记录（`null` = 正常）。管理页据此切换「终止 / 恢复运行」按钮，见 §24.7。文件读坏时 `termination.corrupt` 为 `true`（仍按已终止处理） |
| `watchdog` | 监护进程（`data/watchdog.pid` 存活检查）；**没有它，重启 = 永久停机** |
| `sweeping` | 待扫/正在扫的 puzzle 号——**从磁盘痕迹反推**（有 key 文件、没有结论性 `_sweep.txt`，即 `watchdog.unswept_puzzles()`）。扫币跑在 watchdog 进程里，hub 问不到它的内存；`vault` 为空时恒为 `[]` |
| `migrating` | `data/migrate/` 里未执行/正在执行的迁移任务（`migrate.pending_jobs()` 的白名单投影，**不含私钥**）；迁移不套 `vault` 的门 |
| `migrate_identity` | 管理员内存身份登记表的状态：`live` = 请求头 `X-Admin-Pubkey` 那把身份现在是否有效（不传头恒 `false`），`ttl_s` = 身份 TTL（1800），`registered` = 当前存活身份数。`live=false` 时迁移 tab 置灰，需重新输密码 |

### 24.5 `POST /api/admin/logout`

**故意不鉴权**：凭证已过期/改密码作废时前端也得能清干净，否则用户卡在"登录态在但什么
都干不了"的界面上。只动调用者自己的 cookie（`delete_cookie`），清不掉别人的任何东西。
请求体可选 `{"pubkey": "…"}`：带上就顺手撤销那把管理员内存身份（best-effort，端点不鉴权，
TTL 才是兜底）。→ 200 `{"ok": true}`。

### 24.6 `POST /api/admin/restart`

```
请求  {"confirm": true, "force": false}
200   {"ok": true, "pid": …, "watchdog_pid": …, "note": "…"}
400   {"detail": "需要 confirm: true"}
409   {"detail": "没有存活的 watchdog…"}     ← force 可越过
```

行为：**先答 200**，后台线程 `sleep(1)` 后 `os.kill(getpid(), SIGTERM)`——uvicorn 在
`uvicorn.run()` 里装了信号处理器，SIGTERM 走优雅关闭（lifespan 收尾、连接排空），
然后 watchdog 的健康检查发现它不在了、把它拉起来。延迟 1 秒是给响应写回浏览器的时间。

- **用 SIGTERM 不用 `os._exit`**：后者跳过 lifespan 收尾（hub.db 连接、后台回收任务）。
- **没有存活 watchdog 就 409**：这是端点的主要价值。hub 自己没有任何进程管理器，
  没人拉起它就是静默的永久停机；`data/watchdog.pid` 是唯一能证明"我死后有人管我"的
  证据。操作者知情时用 `{force: true}` 越过（管理页在这种情况会先弹更重的 confirm）。
- **不需要"扫币在飞就拒绝"的闸**：扫币已整体搬进 watchdog，重启 hub 不影响它。
- `_request_exit` 是模块级函数，测试里必须 monkeypatch——真发出去就是测试进程自己
  收到 SIGTERM。

### 24.7 `POST /api/admin/terminate`（全局终止所有 client）

场景：btcpuzzle 等外部平台已经算出私钥、资产已被转走，lanhub 再跑没有意义；而管理员
可能**不在 hub 电脑旁边**，需要远程让全场停下。这是与「命中 solved」**分开**的第二种
停止理由——终止不代表 puzzle 解出来了。

```
请求  {"confirm": true, "reason": "btcpuzzle 已解出，资产已转走"}
200   {"ok": true, "created": true, "terminated": true, "code": "TERMINATED",
       "termination": {…}, "note": "已终止：所有 client 将在下一次 claim/heartbeat（≤30s）停止扫描。"}
400   {"detail": "需要 confirm: true"}
401   未登录 / 凭证失效
503   管理功能关闭（data/admin.json 缺失或 aph 为空）
```

| 响应字段 | 说明 |
|---|---|
| `created` | `true` = 本次新建；`false` = 已处于终止状态（**幂等**，保留第一次的 `at`/`reason`/`actor_ip`，不覆盖） |
| `terminated` / `code` | 恒为 `true` / `"TERMINATED"` |
| `termination` | 落盘的终止记录：`version`、`code`、`puzzle_number`（尽力读取，读不到为 `null`）、`at`（UTC ISO8601）、`reason`（≤500 字符，可空）、`actor_ip`（请求来源） |

**行为**

1. 原子写 `data/terminated.json`（0600，tmp + fsync + `os.replace`；`termination.py`）。
   文件存在 = 已终止。**放 data/ ⇒ gitignored、hub 重启后仍生效**（watchdog 把 hub
   拉回来也一样）；hub 启动日志会醒目提示「全局终止生效中」。
2. 广播到三类客户端（详见 §5、§6、§19）：
   - `GET /api/status` → HTTP 200 + `terminated: true` / `termination` / `code`（**不是**
     HTTP 错误：仪表盘和旧客户端的轮询照常工作）；`meta.solved` **保持不变**（不误报命中）。
   - `POST /api/chunks/claim` / `heartbeat` → `solved: true` **兼容字段**（旧 Rust client
     唯一可靠的停止信号）+ `terminated: true` / `code`（新客户端据此区分）。在跑的
     worker 最迟下一次心跳（≤30s）就停。
   - `POST /api/claim-range` / `heartbeat-range` → HTTP **410 Gone** + `code`。
3. **不杀 hub、不杀 watchdog**：管理员还要靠它们看状态、点「恢复运行」。`/api/win`
   （迟到的私钥仍然值得落盘）、已认领 chunk 的 done/release、扫币与迁移都照常可用。
4. **fail-closed**：文件存在但读不了 / 不是 JSON 对象 → 仍按已终止处理（记录带
   `corrupt: true`，`reason` 说明原因）。绝不因为一份坏文件就把全队放出去扫。

### 24.8 `POST /api/admin/resume`（解除终止、恢复派活）

```
请求  {"confirm": true}
200   {"ok": true, "resumed": true, "terminated": false,
       "note": "已恢复：client 下一次 claim 即可重新领到任务。"}
400   {"detail": "需要 confirm: true"}
401   未登录 / 凭证失效
503   管理功能关闭
```

删除 `data/terminated.json`。`resumed` = 是否真的删掉了一份文件（幂等：本来就正常时
为 `false`，仍回 200）。**不重启 hub**：下一次 claim 立刻恢复派活；在跑的 client 已在
终止期间退出，需要它们自己重新启动（`/admin` 的状态页不管理 client 进程）。手工
`rm backend/data/terminated.json` 等价——文件就是唯一状态。

### 24.9 页面与实现

- 管理页 `http://<hub-ip>:42069/admin`：**导航栏里没有入口**（`App.vue` 不加链接），
  只认直链。未登录时整页空白，只有一个密码输入框 + 确认按钮；登录后是运行状态面板 +
  重启/退出按钮。**终止**是独立面板：填原因（可选）→「终止所有 client」（浏览器
  confirm 二次确认）；已终止时面板换成红色横幅 +「恢复运行」。终止状态从
  `GET /api/admin/session` 读，不额外轮询。生产环境由 `main.py` 的 SPA 回退兜住。
- 后端：`backend/app/adminauth.py`（哈希/存储/限流/依赖）+ `backend/app/termination.py`
  （终止状态的读写/幂等/fail-closed）+ `backend/app/routes.py` 文件末尾的管理段。
- 前端：`frontend/src/views/Admin.vue`（`sha512Hex()` = `@noble/hashes/sha2.js`）、
  `frontend/src/api.ts` 的 `adminAuth`/`adminSession`/`adminLogout`/`adminRestart`/
  `adminTerminate`/`adminResume`/`mergeBtcPuzzle`/`adminMigrate*`、
  `frontend/src/router.ts` 的 `/admin` 路由。
- 测试：`backend/scripts/test_admin.py`（204 项，**不向测试进程发 SIGTERM**；含终止
  状态机的 14 项 + 路由端的 ~35 项 + merge 记账，sandbox 把 `TERMINATION_FILE` 指到
  临时目录，绝不碰真实 `backend/data/`）。
- 相关：`backend/app/watchdog.py`——**扫币与 hub 监护已整体移出 hub 进程**，它不再是
  HTTP 端点而是独立常驻进程（运维手册见 [`docs/admin.md`](admin.md) §7）。本节只覆盖
  hub 侧的管理通道。

---

## 25. GET `/api/lookup`（单 key / 区间状态查询，只读）

Home 页「查询」抽屉的数据源（`frontend/src/components/LookupPanel.vue`）。回答
「某个 key / 某段 keyspace 现在是什么状态」。**只读**：只发 SELECT，不写库、不加表、
不加列（活动保留区间来自 `ranges.py` 的内存缓存，顺带清理过期条目）。

### 参数（两组互斥）

| 参数 | 说明 |
|---|---|
| `key` | 单 key 查询（hex，可短、可 `0x`/`0X` 前缀；短 hex 左补零到 32 字节） |
| `range_hex` | btcpuzzle 风格 range 前缀（如 `3f4f`），宽度按工作库 key hex 位数展开 |
| `start_hex` + `end_hex` | 绝对区间，`end` 独占 |
| `start_hex` + `count` | 从 `start_hex` 起覆盖 `count` 个 key（十进制，≥1） |

`key` 与区间参数互斥。区间三种形式与 §18 的 merge **同一套
`PuzzleService.resolve_merge_range`**（前缀宽度、`0x`/大小写、互斥与 meta 越界校验
全部一致），所以管理页看到的解析结果 = 查询抽屉看到的区间。

### 语义

- chunk 的 `[current, end)` 是**剩余待扫**；`done` = meta 区间内不属于任何剩余区间的
  key（补集，与 §23 的覆盖密度同口径）。finished chunk 的 `current == end`、prune 还会
  整行删除 ⇒ **done 查不到覆盖行是正常的**。
- 状态优先级：`reserved`（§19 的活动保留区间，直扫客户端占着）> `running` >
  `pending` > `done`；重叠时高者胜，区间统计**不重复计数**。
- 单 key 还返回覆盖它的 `chunk`（含 lease 的 `worker_id`/`worker_ip`）与命中的
  `reserved[]`。

### 响应（单 key）

```json
{
  "ok": true, "mode": "key", "key_hex": "000…0110", "in_puzzle": true,
  "status": "running",
  "puzzle": {"number": 71, "range_start_hex": "…", "range_end_hex": "…"},
  "chunk": {"id": 2, "current_hex": "…", "end_hex": "…", "status": 1,
            "worker_id": "pc-1", "worker_ip": "192.168.1.21"},
  "reserved": []
}
```

`status` ∈ `done` | `pending` | `running` | `reserved` | `outside`（meta 区间外，
`in_puzzle: false`）。`chunk` 为 `null` 表示没有剩余覆盖行（done/outside 的常态）。

### 响应（区间）

```json
{
  "ok": true, "mode": "range", "form": "range_hex", "key_hex_digits": 8,
  "scanned": {"start_hex": "…", "end_hex": "…"},
  "total_keys": "65536",
  "counts": {"done": "0", "pending": "65536", "running": "0", "reserved": "0"},
  "segments": [
    {"start_hex": "…", "end_hex": "…", "keys": "32768", "status": "pending", "chunk_id": 12}
  ],
  "segments_truncated": false,
  "puzzle": {"number": 71, "range_start_hex": "…", "range_end_hex": "…"}
}
```

- `segments` = 状态段落（相邻且**同一 chunk / 同一保留区间**的段合并；pending/running
  段带 `chunk_id` 与 lease 的 `worker_id`，reserved 段带 `range_id`）。上限
  `lookup.MAX_SEGMENTS = 300`，超出时 `segments_truncated: true`，但 `counts` 仍是
  完整区间的精确值。
- keys 数一律十进制字符串（keyspace 可超 JS 安全整数）。
- 错误：`400` 形式混用 / 缺参 / 区间越出 meta；`422` hex 格式错（`_HEX_KEY_PATTERN`）。

### 成本

区间查询 = 一次 `chunks` 谓词扫描（`status IN (0,1) AND current < end AND
current < ? AND end > ?`，finished/空行在 SQL 里就滤掉）——现有
`idx_chunks_pending_current` 是 `status=0` 的**部分索引**，本查询还要 running，
用不上它。成本随**命中的 chunk 数**线性增长（每行一个区间对象 + 两个边界事件，
再在 Python 里排序聚合）：实测连续 256-key chunk 的合成库，10 万行 ~0.27 s、
内存增量 ~34 MB；50 万行 ~1.5 s、~176 MB。生产库当前 10 万行量级可接受，但
**整段 keyspace 的大区间查询在超大库上会明显变慢、吃内存**，排查时优先查窄区间。
**不缓存、每次现算**，前端只在用户点「查询」时发一次，不接 5s 轮询。
