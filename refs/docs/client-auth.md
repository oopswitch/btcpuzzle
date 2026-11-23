# client-auth 迭代文档：客户端持久化 + 工作量证明检查点

> 规划/设计蓝本。**已落地（2026-09）**：hub 自身 Nostr 身份（`app/identity.py`，首启缺文件自动
> 生成）、hub.db `clients` 表、`POST /api/auth`（明文登记 + 可选 whitelist/blacklist 名单门，
> **响应用 v1 ECIES 加密信封**返回 hub ID，`app/envelope.py`，§1.3）与 `GET /api/clients`——
> 端点/字段/名单约定见 `docs/remote-api.md` §15–17。**worker_id 双语义 + 记账已落地**——auth
> 过的 client 把 **pubkey 当 worker_id** 干活时，活跃（`last_work_at`）与 keys（heartbeat 增量，
> 弱累计 `total_keys`）回流 `clients`，昵称（旧自由文本 worker_id → auth `name`）供 UI 显示
> （`clients.resolve_pubkey`/`mark_work`，见 §1.2 末尾 + `docs/remote-api.md` §1）；旧自由文本
> 客户端仍匿名可用。
> **业务静态加密信道已落地（2026-09，§1.1 收尾）**：client→hub 请求 / hub→client 响应走
> **v2 静态 ECDH 信封**（transport 透明层，hub `app/wire.py`+`app/transport.py`；luckfind
> `clientauth.rs`+`remote.rs::maybe_authenticate`；vanity_worker.py `load_identity`+
> `auth_register`），契约见 `docs/remote-api.md` §20。**开光 = identity.json 存在**：luckfind 与
> vanity_worker 所在目录有它 → 启动 auth + hub 公钥存内存 + 全业务加解密；**缺失 → 明文匿名昵称
> 运行（opt-in by omission，用户 2026-09 拍板）**；文件在但缺加密库/不自洽 → 显式报错退出。
> **Phase 1 已闭环（2026-09-09）**：上述 auth（明文登记 + 名单门 + v1 信封响应）、hub.db
> `clients`/`telemetry`、worker_id 双语义记账、v2 业务静态信道 = Phase 1 全部功能收尾，已固化入
> CLAUDE.md；文末清单对应项全 `[x]`。剩余未决项均**非阻塞**，归属见文末清单标注：hub.db
> 快照/自检与 win 信封回归测试 = 加固/测试卫生项；auth 轻量 challenge = 推迟（v2 已补业务方向
> 持有证明，更强形态归 Phase 2）；Phase 2 与 telemetry 采集端各属自己阶段。
> **仍未实现（跨仓客户端 / 后续阶段）**：vanity_worker_bpi.py（明文发命中私钥，待给它身份
> 概念）、Python wrapper / WebX 客户端接入、Phase 2 工作量证明。
> 目标消费方：hub 后端 `backend/app/` 与 luckfind 客户端
> `crates/luckfind/src/remote.rs`（及其 `crates/luckfind/docs/remote-protocol.md`）。
> 分两阶段推进：**Phase 1** 打底——把"客户端（client，局域网设备）"变成可持久化、可问责的实体，
> 身份改用 Nostr 密钥、通信加密；**Phase 2** 在其上加工作量证明——claim 时按能力值切任务区间、
> 随机检查点作证，hub 只认"验证通过"的进度。（机器卡片 telemetry 是与两阶段正交的小阶段，见文末。）
>
> 现状痛点（为什么值得做）：每个 client 目前**没有持久档案**——`worker_id` 只是任意 1–64 字符串
> （`routes.py::ClaimRequest` 等模型里的 `worker_id` 字段），capability 只在 claim 当下用于挑块/切块（`config.CLIENT_CAPABILITY`），
> `rate`/`keys` 只放内存缓存（`metrics.py`）重启即清零。更关键的是：heartbeat/release 上报的
> `current_hex`/`end_hex` 进度**hub 零验证地信任**（`puzzle.py` 直接 `UPDATE chunks`）——
> 一台不诚实/出 bug 的 PC 可以把进度虚报到很远处，导致这段 keyspace 被 hub 当成"已扫"，
> 真正的目标私钥可能**永远不再有人扫**。Phase 2 的工作量证明就是为堵这个洞。

---

## Phase 1 —— 引入 client（客户端/设备）数据的持久化

### 1.1 【前置项 0】引入 Nostr 库；身份与通信加密

**身份模型**：服务器端（hub）与各 client 各持一个 Nostr 密钥对（secp256k1）。身份 ID =
Nostr 公钥（64 位小写 hex，`npub` 的裸形式）。**私钥（`nsec`）永不离开各自进程**：
- hub 的私钥存 `backend/data/`（随 data/ 一起被 gitignore，类比已有 key 文件）；首次启动无则
  生成（新增一个小工具脚本，或并入 `main.py` 启动自检）。
- client 的私钥只留在 client 本地（luckfind / VanitySearch wrapper 侧，类比已存在的
  `aman_*.txt` 私钥落盘习惯）。**生成也在本地**——见 §1.5（已拍板：hub 不创建、不分发 client 私钥）。

**通信加密**：双方互相加密/解密，方向 = 本地私钥 + 对端公钥做 ECDH 得出会话密钥后 AEAD 加密。
**已定版实现（2026-09，不引整套 nostr 库——luckfind 为算地址已依赖 secp256k1/SHA256，只补
ECDH + AEAD 层；npub/nsec 只做 bech32 裸解析不做 NIP-19）**：

- **v1 ECIES**（auth 握手，hub→client 一次）：hub 每请求一次性 `eph`，加密到 client 公钥。
- **v2 静态信道**（业务全 POST）：client/hub 用对方**静态**公钥各算同一 pair-key
  `K = SHA-256( x(ECDH(本地私钥, even-lift(对端 x-only 公钥))) )`（x-only 做 even 升点 `02‖x`，
  取共享点裸 x——不用库内置 ECDH 哈希，避免与 Rust secp256k1 对不齐），AES-256-GCM
  （12B nonce / 16B tag，传输全 hex），aad = **发送方**公钥 32B。
- 方向模型同左；对端 x-only 非曲线点（even 升点失败）即拒绝（hub `/api/auth` 对不在曲线上的
  pubkey 直接 422）。实现：hub `app/envelope.py` ↔ luckfind `clientauth.rs` ↔ vanity_worker.py
  三端逐字节一致，确定性向量锁在 `backend/scripts/test_wire.py` 与 `clientauth.rs` `#[test]`。

```
client → hub：加密钥 = ECDH(client_sec, hub_pub)   ← client 解密成功的前提：hub 加密到它真实公钥
hub   → client：加密钥 = ECDH(hub_sec, client_pub)  ← 只有 client 私钥能解开
```

**影响面**：`worker_id` 字段语义从"任意字符串"改为"该 client 的 Nostr 公钥（64 hex）"。
`routes.py` 的 `min_length=1,max_length=64` 约束天然兼容；`worker_leases`/`chunk_claims` 里的
`worker_id` 列与 `metrics.py` 的 `(ip, worker_id)` 键随之承载该 pubkey。**不碰 `chunks`/`meta`
表**（luckfind 的 `INSERT OR REPLACE` 会清附加字段），hub 自有表分层：与 chunk 相关的仍走工作库 `db.py`，`clients` 等跨 puzzle 数据进独立
`hub.db`（见 §1.2）。`worker_*` 字段/租约命名为何保留，见 §1.5 命名约定。

### 1.2 数据库分层：clients 独立成 hub.db（已拍板）

不是所有 client 都做 btcpuzzle 计算，且以后会**更换 puzzle**——所以与 puzzle 无关的 hub 自有数据
放进**独立 SQLite 文件 `hub.db`**，与 luckfind 工作库（`data/{n}.db`，`meta`/`chunks`）分开：
换 puzzle 时整体替换工作库，不影响 `clients`。

| 库 | 内容 | 生命周期 / 约束 |
|---|---|---|
| **工作库** `data/{n}.db` | luckfind 的 `meta`/`chunks`（schema 冻结、`INSERT OR REPLACE` 写）+ 本轮 work 的 hub 自有表 `worker_leases`/`chunk_claims`/`small_chunks`/（Phase 2）`claim_tasks` | 跟 chunk 强绑定，**换 puzzle 随库作废** |
| **hub.db** | `clients`（设备身份档案）、hub 自身身份（Nostr keypair / auth 状态） | **跨 puzzle 存活**；schema 归 hub 自己管，可加列/加表，无 luckfind 兼容约束 |

- `worker_leases`/`chunk_claims`/`small_chunks` 等**留在工作库**：它们按 chunk_id 记"这轮活"的
  租约/快照，换 puzzle 后旧 chunk id 无意义，随库丢弃正合适。
- 两个 SQLite 文件两个连接，各自仍单写者 + WAL；都放 `backend/data/`（gitignore）——hub.db
  同样禁 `rm -rf backend/data` / `git clean -fdx`，启动自检/快照应覆盖到它。
- 配置示意（`backend/config.toml`，env `LANHUB_*` 可覆盖）：
  `[database] path = "data/71.db"`（工作库）+ `hub_db = "data/hub.db"`。

**`clients` 表（在 hub.db，示意 DDL，迭代内定稿）：**

```sql
CREATE TABLE IF NOT EXISTS clients (
    pubkey       TEXT PRIMARY KEY,              -- (Nostr) ID = 64 位小写 hex 公钥
    name         TEXT,                          -- 展示名（client 的人类可读名，可选）
    ip           TEXT NOT NULL,                 -- 最近一次来源 IP
    capability   INTEGER NOT NULL,              -- 声明的能力值（每轮 claim 更新的最近值）
    last_work_at TEXT,                          -- 上次提交 work（心跳/claim/pow）时间戳
    last_login_at TEXT,                         -- 最近一次 auth（登录/登记）时间戳
    total_keys   INTEGER NOT NULL DEFAULT 0,    -- 累计 work 量：该 client 已证实的扫描 key 数
    registered_at TEXT NOT NULL DEFAULT (datetime('now')),
    updated_at   TEXT NOT NULL DEFAULT (datetime('now'))
);
```

**已落地**（2026-09）：定稿定义见 `backend/app/db.py` `CLIENTS_TABLE_SQL`，由 `ensure_hub_tables()`
幂等建表（对早于新列的旧 clients 表用 `ALTER TABLE ADD COLUMN` 增量迁移，见
`_ensure_clients_columns`）。与上示意差异——加了 `version INTEGER` 列、`capability` 声明
`DEFAULT 0`、`ip NOT NULL` 记最近一次来源 IP。下述要点不变。

要点：
- **时间列分工**：`last_login_at` = 最近一次 auth（登记/登录），auth 恒刷新；`last_work_at` =
  "真正干活"的最近时间——干活端点成功后才写（`clients.mark_work`：claim 领到块 /
  heartbeat / done / win），auth **不碰**——避免把"登录时间"塞进"最近干活"列）。新行还没
  干过活 → `last_work_at` 为 NULL。
- **主键 = Nostr 公钥**，自鉴权——后续 Phase 2 收到"能解密"的请求即证明是这把公钥私钥持有者。
- **`clients` = 局域网设备身份，不预设它跑不跑 btcpuzzle**——可能跑 luckfind、可能跑
  VanitySearch wrapper、可能只报遥测、可能暂时空闲；"是否在扫 chunk" 是它的当前角色而非本质
  （这是选 `clients` 而非 `workers` 命名的原因）。
- `capability` 从"claim 瞬态声明"升级为**持久记录**（client 每次声明取最近值；未传保持原值）。
- `total_keys` 累计口径（**已落地为弱累计，2026-09**）：`clients.mark_work` 只对**已登记**
  client 的 heartbeat 自报 `keys` 做**增量**累计（`last_keys` 落库基线，keys 回落=客户端
  重启 → delta 0 仅重置基线；hub 重启不重计）——只挡匿名污染，不挡单台虚报。Phase 2
  （§2.3）验证机制落地后换"**只累计验证通过的 key**"口径，裸上报不再直接进 `total_keys`。
- `ip` 是"最近一次见到"，与 `worker_leases` 的即时 IP 不冲突（后者仍按 chunk 记）。

**现状对照**：此前这些信息散在 `worker_leases`（临时，chunk 扫完即删，且每 chunk 一行）与
内存缓存里，无独立 client 档案。此表补上"这台设备来过、什么能力、干过多少活"。

### 1.3 auth API：首次握手 + 双向交换 ID

`POST /api/auth`。**客户端明文提交自己的信息**（`Nostr 公钥` + 自身档案，可选带 name/
capability/版本号），**hub 用加密信封把 hub 的 Nostr ID 返回给该 client**（已落地；hub→client
方向的 AEAD 信封已定版为 **v1 ECIES**，2026-09，`app/envelope.py`）。

```sh
curl -X POST http://{hub_ip}:42069/api/auth \
  -H 'Content-Type: application/json' \
  -d '{"pubkey": "<client 64-hex>", "name": "mac-mini", "capability": 2199023255552, "version": 1}'
```

**请求**（明文——登记方向无共享秘密，密文只出现在响应方向）：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `pubkey` | string | ✓ | client Nostr 公钥：**64-hex（大小写均可）或 `npub1…`**，hub 归一化为小写 64-hex 作 clients 主键（`app/nostr.py` `normalize_pubkey`；非法 → 422） |
| `name` | string? | — | 展示名 1–128 字符（仪表盘按它/公钥分组）；显式传 `null` 清空 |
| `capability` | int? | — | 声明的能力值（同 claim 语义，≥0）；0 或缺省 = 用配置默认。**只显式提交时覆盖**旧值 |
| `version` | int? | — | 协议版本（≥0），便于后续演进 |

**响应**（hub→client 用 **v1 ECIES 信封**，`envelope.py`）：

```json
{
  "ok": true,
  "pubkey": "<该 client 归一化小写 64-hex>",
  "auth": {
    "v": 1,
    "ephemeral_pubkey": "<64hex 一次性公钥（x-only）>",
    "nonce": "<24hex>",
    "ciphertext": "<hex ct‖16B tag>"
  },
  "client": { "pubkey": "<该 client 64-hex>", "name": "mac-mini", "ip": "192.168.1.10",
              "capability": 2199023255552, "version": 1, "total_keys": 0,
              "last_work_at": null, "last_login_at": "…", "registered_at": "…", "updated_at": "…" }
}
```

**信封 v1（ECIES）**：hub 每请求生成一把一次性 `eph` 密钥对，用
`{hub_pubkey, server_time}` 加密到该 client 的 pubkey 上——**`hub_pubkey`/`server_time` 不再
明文返回**。算法（两端逐字节一致：hub `app/envelope.py` ↔ luckfind `src/clientauth.rs`）：
`shared = ECDH(eph_sec, even-lift(client_pub))` 的**裸 x 32B**（双方对 x-only 做 even 升点，
`d·(−P)=−dP` 只翻 Y 不翻 X）→ `key = SHA-256(shared)` → `AES-256-GCM`，nonce 12B、
aad = client pubkey 32B，传输全 hex。载荷为 UTF-8 JSON：
`{"hub_pubkey": "<hub 64-hex>", "server_time": "<YYYY-MM-DD HH:MM:SS UTC>"}`。

客户端拿到 `auth` 后用**本地私钥 + 信封的 `ephemeral_pubkey`** 解密，然后：
- **解得开** → 载荷只对私钥持有者可读（回应地址 = 请求声明的 pubkey），客户端**验证通过**并
  学到 hub 的 Nostr ID；持久保存（TOFU，luckfind 侧写 `hub.json`，0600），作为后续静态加密
  信道的对端公钥。
- **解不开**（AES-GCM tag 校验失败）→ 信封不是发给这把私钥的（声明 pubkey 与私钥不符/包被
  篡改）→ 拒绝启动，**绝不降级为无身份扫描**。

> **进入本模式 = identity.json 存在（opt-in by omission，用户 2026-09 拍板）**：客户端目录有
> `identity.json` → 期望 auth——缺加密库（vanity_worker 的 coincurve/cryptography）→ **exit(1)**，
> 信封解不开 / hub 拒绝 → **exit(1)**，**文件在就不静默降级明文**。文件**缺失** → 明文匿名昵称
> 运行（worker_id = 昵称，业务不加密，旧行为；luckfind `remote.rs` 与 vanity_worker 同一开关）。
> 三者共享同一 schema 的 identity.json（64-hex `pubkey`/`secret_key`，可复用 luckfind 那份）。

**hub 侧副作用**：`clients` 表 `UPSERT`（`ip` = 请求来源 IP 或 `X-Client-IP`，刷新
`last_login_at`/`updated_at`；**`last_work_at` 不碰**——那是干活端点在 `mark_work` 才写的
"真正干活"时间，见 §1.2 时间列分工）。**auth 只登记/刷新档案，不派活**；客户端每次启动
重复调用（幂等）。name/capability/version **只在显式提交时覆盖**旧值（区分"省略"与"显式传
0/null"，靠 Pydantic `model_fields_set`）。登记即完成昵称绑定：**此后干活端点把该 pubkey 当
`worker_id` 上报**，hub 就认（`clients.resolve_pubkey`）并入账；旧自由文本 `worker_id` 客户端
照旧匿名（§1.2 双语义 + `docs/remote-api.md` §1）。

**登记前名单过滤（已实现，`app/authlist.py`）**：hub 数据目录下有名单文件才启用——
`[auth] whitelist` / `[auth] blacklist`（默认 `backend/data/whitelist`/`blacklist`，gitignored，
操作者手放；每行一个 pubkey，64-hex 或 `npub1` 都认，`#` 注释/空行忽略）。whitelist 文件在 →
该 pubkey 必须在列；blacklist 文件在 → 不得在列；两表都在 → **blacklist 优先**。命中 → **403**，
档案不落库。改名单免重启（每次实时读文件）。路径/格式/判定详表见 `docs/remote-api.md` §17。

> **安全边界（信任模型）**：v1 信封把 hub→client 方向从「明文回显 hub 公钥」升级为「回应只对
> 持那把 client 私钥者可读」——`hub_pubkey` 不再明文过 LAN，旁观的其它 client/设备读不到。
> 它同时给客户端一个自洽性检查：解开的载荷是发给**它声明的 pubkey** 的。但**它本身不认证
> hub**：任何知道 client pubkey 的人都能伪造一个信封（请求方向是明文），所以 hub 身份的
> 真实性仍靠**首次使用即信任（TOFU）**——luckfind 把解出的 hub ID 固化进 `hub.json`，下次
> 不一致即拒绝（vanity_worker 纯内存，每启动 auth 重拿）。
>
> **业务方向的静态加密信道（§1.1 收尾，已落地）**：client→hub 用 **v2 静态信道**信封——
> 持有证明落在 `wire.unwrap`（只有持该 client 私钥者能造出按 pair-key `K` 加密、aad = 该 client
> pubkey 的请求 → hub 解得开 ⇔ 请求确实出自该 client），是对 v1「hub 能解开 ⇔ 收件人是 hub」的
> 补强。对端公钥用本次 TOFU 学到的 hub ID。局域网可信场景下 TOFU 可接受；需要更强可另做带外 pin
> （开放项）。

### 1.4 【已实现】客户端启动时调 auth，声明身份 + 学 hub ID

luckfind `remote.rs` 已在启动流程接入（`connect()` 校验之后、首次 claim 之前）：读本地
`identity.json` → `POST /api/auth` 明文登记 → 解 v1 信封拿 hub ID → TOFU 写 `hub.json`
（`src/clientauth.rs` / `remote.rs::maybe_authenticate`；**identity.json 缺失 → 明文匿名昵称**，
见下方身份门禁）。时序与字段见 luckfind `docs/remote-protocol.md` ①a 与 hub
`docs/remote-api.md` §15。其余客户端（vanity_worker.py `load_identity`/`auth_register` 已镜像，
2026-09）接入同理。

**身份门禁（opt-in by omission，用户 2026-09 拍板）**：identity.json **存在** → auth 轨，登记
成功后 `worker_id` 切到自身 pubkey、hub 公钥存内存，此后全部业务请求/响应走 **v2 静态信道
信封**（§1.1 收尾；hub `wire.unwrap` 要求已登记 + 内层 worker_id = 信封 pubkey）。文件**缺失** →
明文匿名昵称运行（worker_id = 昵称，业务不加密）。文件在但**缺加密依赖 / 不自洽 / auth 被拒 /
信封解不开** → 显式报错退出，不静默降级。vanity_worker 侧缺 coincurve/cryptography 即有身份文件
也 exit(1)；luckfind 无此问题（Rust 原语内置）。

**Phase 1 变更清单（破坏性，落地形态 = 身份门禁收紧而非一刀切）**：
- `worker_id` 字段语义双轨（§1.2 + `docs/remote-api.md` §1）：auth 轨 = 该 client 的 Nostr 公钥
  （64 hex）；匿名轨 = 自由文本昵称，零账本。luckfind / vanity_worker 已迁移。
- 已登记 client 的业务请求走加密信封（外层 `{pubkey, enc}`，见 §1.1 方向模型）；匿名/明文旧
  请求直通（transport 只看 body 带不带 `enc`）。
- 新增 `POST /api/auth`、`clients` 表（**hub 后端已落地**，2026-09，见 §1.3）；`worker_leases`/
  `chunk_claims` 不改列。
- `metrics.py` 内存键改为 `(ip, pubkey)`；`rate`/`keys` 仍是瞬态（可并入 `total_keys` 趋势）。

### 1.5 命名与身份密钥归属（已拍板）

**实体命名**：注册到 hub 的每台局域网设备统称 **client**，持久表为 `clients`（每台设备一行），
不预设它跑不跑 btcpuzzle（见 §1.2）。因此代码里现存的 **`worker_id`/`worker_leases` 保留原名**——
它们描述的是"该 client 正在干 chunk 活"这个角色（字段 = 干活主体的标识、租约表 = 干活期间的
租约），不是设备本体；后续是否重构为 `client_id`/`client_leases` 属可选项，本文不替迭代拍板。

**身份密钥 = client 自生成**（不做 hub 集中签发，不在 hub 托管网页里生成）：
- client 首次运行在**本地**生成 Nostr 密钥对（luckfind 已带 secp256k1；Python wrapper 用
  coincurve 同级依赖即可），私钥落本地 identity 文件（0600、gitignore，类比 `aman_*.txt`），
  随后 `POST /api/auth` 只上报 pubkey + 档案——操作者零步骤；
- **hub 从未经手 client 私钥**。理由：① hub 是最该假定可被攻破的单节点，集中签发 = 一锅端；
  ② Phase 2 "解得开 ⇔ 持钥属实" 的绑定只在审计者（hub）**没持有**被审计者私钥时才有意义，
  否则退化成 hub 自说自话，key/PoW 白做；
- 前端网页只做**登记/展示**（pubkey ↔ 显示名），不生成、不持有私钥——页面由 hub 托管，生成即泄；
  且浏览器 WebCrypto 不支持 secp256k1（只有 NIST 曲线），本就该绕开。

---

## Phase 2 —— 对 client 的工作量证明机制

### 2.1 claim 时 hub 基于客户端能力值设计 task（任务区间 x～y）——【决策定稿】保留物理拆分

> **定稿注（2026-09-09，hub 先行；2026-09-10 补 Rust 客户端镜像；2026-11 改为默认可用 +
> 客户端自选）**：Phase 2 的 **hub 侧已闭环**，按 §2.1-2.4 锁定设计（物理拆分保持、6 proof
> keys + sentinel、全窗 digest、无奖励只 verified 记账）；**pow 默认可用，但不再由配置强制**：
> 客户端在 `POST /api/chunks/claim` 里带 `"pow": true` 才进 pow 模式（缺省 = 普通 claim，
> 旧客户端行为不变），hub 侧只留 `[pow] enabled` 紧急回退总闸（默认 true）。**luckfind
> （Rust）客户端镜像已落地**（本地提交未推，细则见其 `docs/remote-protocol.md` §8），其
> claim body 已在 **auth 轨**带 `"pow": true`（匿名轨刻意不带——hub 对匿名 + pow 回 400；
> 缺该字段 = 自动退回普通 done 轨）；**vanity_worker 的 Python 半边仍是待决清单项**。协议级契约（claim task 结构、
> `POST /api/pow`、窗口冻结、状态码）以 `remote-api.md` §21 为准，本节记设计与决策。

原设计点：claim 命中 chunk 后是否继续把宽 chunk **物理拆成新行**、交恰为 capability 宽的
窗口（现状），还是改在 chunk 行上做**逻辑任务切分**（不拆表、靠 verified 上报推进
`current`/`end`、`claim_tasks` 记边界）——**落地时定**。

**已定**：**保留物理拆分，不做逻辑任务切片**。拆分 + `small_chunks` 注册表 + 双翼回退
（rollback 双翼合并）已闭环、lease 与 running 行同构；逻辑切片要另写挑选/回收/rollback
一套，还动摇"一块 = 一行 = 一租约"的既有不变量。pow 的任务区间**不是新切一个区间**，而是
**本次认领物理交出的那个窗口**：

| 拆分情形 | 交出窗口 = task 区间 `[x,y)` |
|---|---|
| 普通块从 end 侧切右片 | `[d, end)`（capability 宽） |
| 超大块随机位置内切窗口 | `[lo, hi)`（原 chunk 行已收缩到此） |
| 宽度 ≤ capability 不拆分整块直交 | `[cur, end)`（行本来就是） |

即 `task.x/y == granted.current_hex/end_hex`，天然同源。hub 把窗口登记进 `claim_tasks`（新
hub 自有表，`x_hex`/`y_hex`/`worker_id`/`expected_digest`/`proof_hash160s`）并随 claim 下发
proof 目标。

### 2.2 证明设计（claim 响应附带）——【决策定稿】6 proof keys + sentinel + 全窗 digest

原 §2.2 设想 5 检查点 + `commit_sha256` + 逐点提交。**落地收紧**（用户拍板参照
btcpuzzle.info）：

- **proof 个数 = 6**（用户给 5-6 个点；`powproof.PROOF_COUNT` 常量，**非配置项**——曾有过
  `POW_PROOF_COUNT` 旋钮，因能把 N 配到超出客户端 78 槽候选缓冲、换来无界弃窗翻搅而去掉）
  + **`sentinel_ends`**：`k0 = x+1`、`k_last = y−1`——把证明钉到紧贴两端，逼近全窗遍历。
  否则 N 个随机点平均只证到 ~(N−1)/N 窗（原 §2.4-1 担心的"最远随机点只到 ~3/4"正是被
  sentinel 堵的洞）。
- 公布每个 proof key 的 **hash160**(压缩 secp256k1 pubkey)——与真实 target 同一比较管线，
  worker 每 key 只多比 N 个 20 字节（顺扫/反扫命中时当场就知道该 key 值）。
- **提交粒度 = 全窗 digest（all-or-nothing）**：客户端集齐全部 proof keys 后 `POST /api/pow`
  交 `HashedProofKey = SHA256(升序 32B-BE concat)`，hub 以 `expected_digest` 比对。**无部分
  credit**；原设想的逐点提交与 `commit_sha256` 承诺字段作废（无需存裸 proof keys）。

hub **只落 `expected_digest` + proof 的 hash160**（`claim_tasks.proof_hash160s` JSON），裸
proof keys 出 `build_task` 即弃（`backend/app/powproof.py`）——库泄漏推不出 proof keys、
worker 无法只奔 proof 位置跳扫。防伪论证同前：下发的是 160 位哈希，伪造须 2^160 级原像搜索，
唯一现实路径是逐 key 扫到该位置。

**claim 响应（已实现）**：`chunks[]` granted 项在 pow 时带 `task` 键
（`{task_id, x_hex, y_hex, proof_hash160s}`，`task_id` 后续提交用；**不带 count 字段**——
proof_hash160s 数组长度即个数，客户端按数组长度走），见 `remote-api.md` §21.1。task 键缺省
= 无 pow 语义（没带 `"pow": true` / 匿名轨 / 窗宽 < PROOF_COUNT+1），客户端按老 done 直过。

### 2.3 pow API：客户端提交全窗 digest，hub 验证后终态化（已实现）

`POST /api/pow`（自动被 transport envelope §20 保护——POST /api/* 且 ≠ /api/auth，无需另设
加密载荷；局域网可信下明文直连同样收，验证本身靠 digest）：

```json
{ "worker_id": "<client 64-hex>", "task_id": 42, "chunk_id": 4,
  "hashed_proof_key": "<64-hex = SHA256(升序 32B-BE concat)>" }
```

**hub 验证链**（`PuzzleService.verify_pow`，状态码 400/404/409 见 `remote-api.md` §21.3）：
task 存在且 `active`（404/409）→ 提交者 `worker_id` 归一化 == `task.worker_id`（同一条已登记
pubkey，409）→ `task.chunk_id` == 提交 chunk_id 且该 chunk 此刻 running、lease 属同一 worker
（409）→ digest == `expected_digest`（不等 **400**，task 保持 active、租约内可重试）。

**收敛成功**（all-or-nothing）：
1. 按 **task 存下的窗口 `[x,y)`** 终态化 chunk（`current=end=y`、`finished`、
   `completed_chunks+1`、删 lease、出小池）——不读 chunk 行 current（窗口冻结语义，task 快照
   天然防任何并发挪动错位）；整块直交时 y==行 end 亦然收敛；
2. task → `verified`（单次收敛，不可重复提交）；
3. `clients.total_keys += (y−x)`（`record_verified`，verified 口径）。

**与现有上报的关系（落地收紧）**：原 §2.3 设想的"pow 下 heartbeat 不再推进进度、release 改
交回已证部分"只对**挂了 active task 的 chunk**生效（窗口冻结：heartbeat 只续租、release=弃
整窗、done 409）；**无 task 的 chunk**（没带 `pow` / 匿名轨 / 窄窗 / 紧急总闸关）
heartbeat/release/done 照旧——缺省 `pow=false` ⇒ 全旧行为逐字节不变。命中仍走
`POST /api/win`，win 终态化 chunk 时 active task 一并作废（真命中优先级最高）。

> **2026-11 增补（纯 UI 遥测）**：active task 的窗口上，客户端每命中一个新 proof 仍会发一次
> heartbeat，带 `proofs_done = k`（不带 `current_hex`/`end_hex`）。hub 按 `chunk_id` 存内存
> (`metrics.update_proofs`)，经 `/api/status` 的 `chunks[].pow{task_id,total,done}` 给前端画
> `k/N`。它**不推进窗口、不产生 credit、不可验证**——冻结语义与全窗 digest 收敛不变；
> 详见 `remote-api.md` §6/§21.5。

### 2.4 诚实边界 / 攻击面——【决策定稿】

原 5 条开放项，落地逐条收口（不再挂起）：

1. **端点 x/y 不是证明，sentinel 消尾巴**：真正约束在 proof keys。原担心随机点只证到 ~3/4 窗，
   `sentinel_ends` 把最右 proof 钉在 `y−1` 直接堵死——证到 `y−1` ⇔ 近全窗，`(y−1, y)` 单 key
   尾巴可忽略。
2. **奖励粒度【定稿：无奖励机制】**：用户明确只保留**验证过的工作量（keys 数 → total_keys）**，
   不做奖励。`keys_scanned = y−x` 全窗记账，sentinel 保证确被扫过；整窗记完即 finished 不再
   重发，原担心的"尾巴未证就被当已扫 / 双扫"因 sentinel + 全窗记账消失。
3. **中途停车（release/park）【定稿：无部分 credit，整窗回 pending 重扫】**：active task 的窗
   口 park 字段被忽略，整窗回 pending + task cancelled——比"推到上一已证点丢小段 credit"更
   干净的有意收紧。窗口 = capability 宽（默认 ≥ 6.5M keys），被打断重扫是可接受成本。
4. **反向扫（REV）**：digest 恒按升序 32B-BE concat（与扫描方向无关），正/反扫集齐即同值；
   sentinel 双端各钉一个，两方向都会集齐。方向仅审计用途，不影响验证/记账。
5. **`total_keys` 口径【定稿：per-client verified 口径】**：**进了 pow 模式的 client**
   （`clients.pow_mode=1`，首次真挂上 task 时置位、粘性）`total_keys` 主体来源 =
   `/api/pow` 逐窗 `y−x`（裸上报 `keys` 只作瞬态趋势 + 刷活跃，不再弱累计，防双计）；
   一直走普通 claim 的 client（含 pow 默认可用但自己不 opt-in 的）弱累计逐字节不变。
   粘性是为了防双计：切回普通 claim 时 `last_keys` 基线跨模式无法安全重算，恢复弱累计会
   把已 verified 的 keys 再按自报加一遍。**例外（2026-11）**：管理端
   `POST /api/merge-btcpuzzle-info` 可选带 `npub`，把本次实际并入的 `keys_scanned` 记进
   同一本账（`clients.record_merged`）——这是管理员对"该 client 跑了那段外部 pool"的背书，
   与 pow verified 并列，**不受 `[pow] enabled` 影响**（pow 开时也写）。故 pow client 的
   `total_keys` = verified + 管理端合并背书，不是严格的 verified-only；两来源都不经过
   worker 自报。

**hub 侧落地范围（已实现）**：新增 `claim_tasks` 表（`db.py`/`schema.py` HUB_OWN_SQL 双镜像）
+ `POST /api/pow` + claim 带 `"pow": true` 时 granted 项带 `task` + active-task 窗口冻结/
取消点（release 弃窗 / win / reclaim / rollback / merge / prune）+ `/api/status` 顶层
`pow_enabled` + `[pow]` 紧急总闸默认开。拆分/`small_chunks`/rollback 原样保留（§2.1 决策）。**luckfind 客户端镜像已落地**
（2026-09-10）：`remote.rs` 解析 grant 的 `task`、扫描循环加 proof hash160 比对（命中走独立
sink、不碰全队共享的 hit/stop 标志）、集齐后 `POST /api/pow` 收敛；CPU 与 GPU 两条路径同批
（缺一即 livelock）。**vanity_worker 的 Python 半边仍待做**（身份门禁已就位：identity.json
在即 auth 轨）。**默认可用 + 客户端 opt-in 的落地顺序是安全的**：客户端不主动带
`"pow": true` 就不会拿到 task，旧行为不受影响；真机验证（CUDA/Metal 端到端）只需在
个别客户端上先 opt-in，不必再改 hub 配置。

---

## 机器卡片与动态遥测（telemetry —— 与 Phase 1/2 正交的小阶段）

> 目标：给每台 client 一张卡片——"这台设备是谁、现在在跑什么负载、CPU/GPU 温度与占用"。
> 浏览器（WebX）拿不到硬件温度；动态遥测只能由每台机器上**本来就常驻、且认识 hub 的客户端进程**上报。

### 舰队形态（已确认）
- **luckfind native 机器**：常驻 Rust `--remote` 客户端，直接跟 hub 交互。
- **VanitySearch 机器**：**常驻 Python wrapper** 负责与 hub 交互（claim/heartbeat/…），拿到 chunk 后
  spawn 一次 VanitySearch 去干活；wrapper 存活期间无需人工干预。
→ 每台机器都至少有一个 hub-facing 常驻进程 = **遥测载体**。**结论：不需要再装独立 daemon**，遥测作为
这些常驻进程里的一个解耦模块/线程即可（无需为 telemetry 单独写一个每 PC 的程序）。

### 为什么不进 heartbeat / 落 hub.db
- **不进 chunk heartbeat**：heartbeat 是 chunk 级、只在持有 lease 时发；wrapper 等 VanitySearch
  跑完、或两轮 claim 之间的空闲时刻进程仍活着，遥测该照发。且 Phase 2（§2.3）已把 heartbeat 收窄为
  "刷 lease 存活 + 瞬态 rate/keys"——遥测另开机器级通道，两者互不承载。
- **动态遥测落 hub.db**（**推翻早稿"不落库"**，2026-09 拍板落地）：hub.db `telemetry` 表
  **每设备一行最新快照**（`(worker_ip, worker_id)` 主键 upsert，payload 整包 JSON）——跨 hub
  重启仍能列出 known 设备并标离线。不改 `chunks`/`meta` 列、不碰工作库。静态档案（机型/平台/
  CPU·GPU 型号/版本）仍走 Phase 1 的 `auth` + `clients` 表（持久化，放 hub.db，届时与 telemetry
  以 pubkey 关联）。

### hub 侧：新增 `POST /api/telemetry`
机器级、~5s 节奏、与 chunk 无关。`worker_id` 字段在 Phase 1 后 = 该 client 的 Nostr 公钥
（命名见 §1.5）。

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `worker_id` | string | ✓ | client 身份（Phase 1 后为 pubkey） |
| `cpu` | object? | — | `{temp_c?, load_pct?, freq?}` |
| `gpu` | array? | — | 每卡 `{name, temp_c?, load_pct?, vram_used?, vram_total?}`（可多卡） |
| `mem` | object? | — | `{used, total}` |
| `up_s` | int? | — | 进程/机器已运行秒数 |

```json
{ "worker_id": "pc-1", "cpu": {"temp_c": 61.0, "load_pct": 42.0},
  "gpu": [{"name": "RTX 4090", "temp_c": 58.0, "load_pct": 90.0, "vram_used": 8.1e9, "vram_total": 24e9}],
  "mem": {"used": 12.3e9, "total": 64e9}, "up_s": 86400 }
```

- hub 按 `(ip, worker_id)` **upsert 到 hub.db `telemetry` 表**（每设备一行最新快照；只带 worker_id
  的裸上报同样登记存在 + 刷在线时间）。`/api/status` 把当前**在跑 worker** 并入其设备 telemetry
  快照（`telemetry`/`online` 键）；另 **`GET /api/devices`** 全列 known 设备（含空闲/离线、跨重启
  保留）。Phase 1 后与 **`clients` 表（骨架）＋ 负载标签**合并成卡片。
- **负载标签零探测**：谁上报遥测 = 什么负载（wrapper=VanitySearch、luckfind=native），GPU 利用率字段
  表示"现在是否真在跑"——不需要读进程表。
- 在线/离线判定复用 reclaim 式超时：超过 `[telemetry] offline_seconds`（默认 60s = ~5s 节奏 ×12）
  无上报即标离线（与 chunk lease 存活性解耦）。

### 客户端侧（两边镜像，各一个解耦小模块/线程，独立于扫描主循环）
- **Python wrapper**（最容易）：psutil（load/mem）＋ `nvidia-smi --query-gpu=name,temperature.gpu,
  utilization.gpu,memory.used`（或 pynvml）——无需额外依赖。
- **luckfind Rust**：各 OS 采集器（macOS SMC/`sysctl`、Linux `/sys/class/thermal`、NVIDIA NVML），
  类比已有的后台 status-line 线程（`remote.rs`）。
- **WebX 浏览器**：读不到温度 → 不传温度字段，或只传 `navigator` 能给的（核数/内存/GPU 型号），
  卡片对应格显示"—"。

### 与 Phase 1/2 的关系
- worker_id = client 身份：遥测以该身份上报，"卡片一行 = 一台设备"，衔接 `clients` 表；部分回答
  待决清单里 "heartbeat/status 中 client 视图与 `clients.last_work_at` 合并口径" 一项。
- 通道三分：**lease heartbeat**（chunk 租约存活＋进度）/ **pow**（验证式进度）/ **telemetry**（机器存在＋
  健康），互不承载对方语义。

---

## 待决 / 落地清单（汇总）

> **Phase 1 收口（2026-09-09）**：Phase 1 功能项（下方 `[x]`）已全部闭环。剩余 `[ ]` 均
> **非阻塞**，按 `[标签]` 归属：
> `[加固]`/`[测试]` = 闭环后的卫生项（不挡 Phase 1）；`[推迟]` = 决策后不纳入 Phase 1；
> `[Phase 2]` = 下一阶段工作/未拍板决策；`[telemetry]` = 正交小阶段采集端。

- [x] Nostr 库与 AEAD 信封套件定版（Python 后端 / Rust 客户端各一），**2026-09 落地**：
      后端 `app/nostr.py`（BIP-173 bech32 encode/decode + `normalize_pubkey`，与根
      `scripts/nostr.py` 镜像同步，未引整套 nostr 库）＋ `app/envelope.py`（v1 ECIES：
      一次性 ECDH + even 升点裸 x → SHA-256 → AES-256-GCM，aad=client pubkey）；
      Rust 镜像 `crates/luckfind/src/clientauth.rs`（`shared_secret_point` 取裸 x，
      **不用** `SharedSecret`——其默认哈希随升点奇偶而变，见该文件 docstring）。
      确定性向量两端互解通过（`clientauth.rs` `#[test]` + `envelope.py`）。
- [x] hub 私钥的生成与落盘（`backend/data/identity.json`，gitignore、0600；首启缺文件自动生成）。
      **已落地** `app/identity.py`（2026-09）：与 `scripts/nostr.py create` 同格式全 5 字段，
      现有文件可被 `verify` 校验；文件不自洽/损坏时**报错不静默重建**（换钥会让已登记客户端
      TOFU 失效）。
- [x] client 首启自生成 keypair 与本地 identity 文件规范（0600/gitignore，类比 `aman_*.txt`）。
      **已落地 2026-09**：`scripts/nostr.py create/verify`（`identity.json`：pubkey/secret_key
      64-hex + `npub`/`nsec`（NIP-19 bech32，双格式并存；create 生成、verify 校验三者由
      hex 私钥一致派生）；0600、gitignored）。**luckfind remote 已消费**（`load_identity`
      自检派生一致后用于启动 auth，TOFU `hub.json`）**；vanity_worker.py 同 schema 复用**
      （`load_identity` 同判据，缺 coincurve/cryptography 而有身份文件 → exit(1)）。其余 wrapper
      （vanity_worker_bpi / WebX）消费留待（bpi 见下）。
- [x] 建独立 `hub.db`（`[database] hub_db` / env `LANHUB_HUB_DB`，2026-09 落地）：含 `telemetry`
      表（见下）与 **`clients` 表 + `POST /api/auth`**（2026-09，Phase 1 hub 后端，见 §1.3）。
- [ ] **[加固]** hub.db 快照 / `verify` 式自检策略（clients/hub 身份已跨 puzzle 落库，仍无对应快照/自检；
      误写恢复目前靠手动备份）：`verify_worklist()`/`snapshot_db()` 现仍只对工作库；hub.db 建表
      由启动 `ensure_hub_tables()`（幂等）负责。
- [x] 换 puzzle 操作流程定稿（已落 `backend/data/README.md`「换 puzzle」一节）：停 hub → 整体
      替换工作库（`cp -n` 新库）→ 重启。hub.db 原样保留（telemetry/`clients`/hub 身份跨 puzzle
      存活）；新工作库走启动回收（`RECLAIM_TIMEOUT`），旧 chunk 租约随库丢弃。
- [x] hub 后端 `worker_id` → 该 client Nostr 公钥：worker_id 双语义解析 + 记账 + 昵称
      （2026-09，`clients.resolve_pubkey`/`mark_work`/`auth_identity`；旧自由文本客户端零改动仍
      匿名可用）。**客户端 pairing 已落地（2026-09）**：auth 轨（identity.json 在）下 luckfind
      与 vanity_worker 都用自身 pubkey 当干活 worker_id（`remote.rs::maybe_authenticate` /
      `auth_register`），真正入账；身份缺失 → 匿名昵称轨不建行。
- [ ] **[推迟]** §1.3 信任模型加严：hub 公钥带外 pin 未做（v1/v2 信封下 TOFU 仍在——luckfind 侧
      `hub.json` 固化、不一致即拒，vanity_worker 纯内存每启动 auth 重拿，见 §1.3 安全边界）；
      client→hub 的**轻量 challenge**（auth 附带）仍待。业务方向的持有证明已由 **v2 静态信道**
      补上（§1.1 收尾，2026-09：claim/heartbeat/done/win/release 信封请求 hub 解得开 ⇔ 请求
      出自持该 client 私钥的机器，`wire.unwrap`）；Phase 2 的"解得开 ⇔ 持钥属实"是其更强形态。
- [x] **[Phase 2]** hub 侧工作量证明**已实现闭环**（2026-09-09，§2.1-2.4 决策定稿）：`claim_tasks`
      表 + `POST /api/pow` + claim granted 项带 `task` + active-task 窗口冻结/取消点 +
      `clients.record_verified`（verified 口径）+ `/api/status` `pow_enabled` + **pow 默认
      可用、客户端 claim 时带 `pow:true` 自选**（`[pow] enabled` 仅作紧急总闸，默认 true；
      记账用 per-client `clients.pow_mode`）。契约见 `remote-api.md` §21，实现见
      `puzzle.py`/`powproof.py`/`routes.py`/`clients.py`/`db.py`。
- [x] **[Phase 2]** §2.1 决策（2026-09-09）：**保留物理拆分**，不做逻辑任务切分——
      `small_chunks`/`split`/`prune`/rollback 原样保留；task 区间 == 认领交出的窗口。
- [x] **[Phase 2]** §2.4 决策（2026-09-09）：**无奖励机制**，只 verified 工作量
      `total_keys += y−x`；6 个 proof keys + `sentinel_ends`（钉 x+1/y−1）；park 无部分
      credit、整窗回 pending 重扫。
- [x] **[Phase 2]** **luckfind（Rust）客户端镜像**（2026-09-10，本地提交未推）：`remote.rs`
      解 `task` + 扫描循环 proof hash160 比对（与真实 target 同管线、独立 sink）+ 全窗 digest
      `POST /api/pow`；CPU/GPU 同批。单测 81 passed。
- [ ] **[Phase 2]** **vanity_worker（Python）客户端镜像**（仍待做，跨仓——需先给
      `/Users/jerin/Dev/scripts` 建 git 仓）；连同 pow 真机验证（CUDA `configure_chunk`、
      Metal 端到端）——现在按客户端逐个加 `pow:true` opt-in 验证即可，不需要动 hub 配置。
- [ ] **[Phase 2]** Phase 2 下 heartbeat / status 中 client 视图（`last_heartbeat` 现读自
      `worker_leases.heartbeat_at`）与 `clients.last_work_at` 的合并口径（随客户端镜像一起收）。
- [ ] **[测试]** 命中路径（`/api/win`）在加密信封下的错误语义（409/已 solved 照旧）回归测试。
- [ ] **[telemetry]** telemetry 采集落地：Python wrapper（psutil/nvidia-smi）与 luckfind Rust（各 OS NVML/SMC）各一小模块。
- [x] `POST /api/telemetry` 路由 + hub.db `telemetry` 表 upsert（每设备一行）；`/api/status`
      worker 并入（`telemetry`/`online` 键）+ `GET /api/devices` 读口 + `[telemetry] offline_seconds`
      离线判定（已落地，2026-09）；卡片 UI 与各上报端（wrapper/luckfind/WebX）留待后述。
- [ ] **[telemetry]** WebX（浏览器）缺测字段的卡片表现（"—"）；遥测节奏 ~5s 定稿。

## 参考

- 数据库分层：工作库（luckfind `meta`/`chunks` schema 冻结 + 本轮 hub 自有表
  `worker_leases`/`chunk_claims`/`small_chunks`/`claim_tasks`，见 `backend/app/db.py`）
  与 **hub.db**（`clients`/hub 身份，schema hub 自管）。工作库**不能给 `chunks`/`meta`
  加列**，见
  `CLAUDE.md`；两库都放 `backend/data/` 下 gitignore。
- claim/拆分/心跳/release 现状：`backend/app/puzzle.py`、`backend/app/routes.py`、
  `backend/app/config.py`（`CLIENT_CAPABILITY` / `BASE_WIDTH_RANDOM` / `MAX_CHUNKS`）。
- 瞬态指标与方向缓存：`backend/app/metrics.py`、`direction.py`。
- 客户端（消费方）视角：luckfind `crates/luckfind/src/remote.rs` 与
  `crates/luckfind/docs/remote-protocol.md`。
- 遥测采集候选：psutil / `nvidia-smi`、NVML（GPU 温度/利用率），`/sys/class/thermal`、SMC（CPU 温度）。
- 加密载荷规范：Nostr NIP-44 等（算法随所选库定，见 §1.1）。
