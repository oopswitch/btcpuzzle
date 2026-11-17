# 管理端：`/admin` 页面、`/api/admin/*` 与 watchdog

三件事一起落地（2026-09）：hub 的重启端点、管理页的鉴权，以及把扫币从 hub 进程搬进
独立的 watchdog 常驻进程。三者是同一个决定的三面——

**hub 自己没有任何进程管理器**（仓库里没有 launchd plist / systemd unit），所以
"重启 hub"这个需求本身就要求先有人能在 hub 死后把它拉起来。sweep 恰好是另一个"必须
有东西在 hub 之外活着"的角色：它原本是 hub 里的 `daemon=True` 线程（`sweep_async`），
hub 一重启就被杀掉，最坏情况是**交易已广播、记录没落盘**——7.1 BTC 转走了而 hub 上
没有任何痕迹。于是把这两件事合成一个 watchdog：它盯 data/ 里的私钥文件自动扫币，
同时监护 hub 进程。重启因此变成"让 hub 优雅退出，watchdog 把它拉回来"，而扫币完全
不受影响。

2026-10 在同一套地基上加了一条**资金通道**：管理页的「迁移」tab——给一把源私钥
（hex / WIF / BIP-32 xprv + 派生路径）和一个目标地址，把该私钥名下地址的余额全额转
过去。执行同样交给 watchdog（同一条理由：广播不能跑在会被重启杀掉的进程里），而**私钥
不许明文过局域网 HTTP**：管理页在输密码时当场生成一把内存密钥，迁移请求走 client ↔
hub 那条已有的 v2 加密信封。§6 是它的全文。

---

## 1. 端点总览

| 端点 | 鉴权 | 行为 |
|---|---|---|
| `POST /api/auth-admin` | 无（**它就是登录**） | `{hash, pubkey?}` → 200 `{ok, expires_in:1800}` + `Set-Cookie: lanhub_admin=<hash>; Max-Age=1800; Path=/; SameSite=Strict`。带 `pubkey` 时额外回 `{pubkey, auth}`（v1 ECIES 信封）并把该公钥登记成存活的管理员身份。401 密码错；429 限流；503 管理功能未启用 |
| `GET /api/admin/session` | 必需 | `{ok, pid, uptime_s, puzzle_number, vault, terminated, termination, watchdog:{running,pid}, sweeping[], migrating[], migrate_identity:{live,ttl_s,registered}}`，可选头 `X-Admin-Pubkey` |
| `POST /api/admin/logout` | **故意不鉴权** | 清 cookie；带 `{pubkey}` 时顺手撤销那份内存身份（best-effort） |
| `POST /api/admin/terminate` | 必需 | `{confirm:true, reason?}` → **全局终止所有 client**（写 `data/terminated.json`；status/claim/heartbeat 广播，range 端点 410）。**不杀 hub / watchdog**，见 §5 |
| `POST /api/admin/resume` | 必需 | `{confirm:true}` → 删除终止状态、恢复派活（**不重启 hub**），见 §5 |
| `POST /api/admin/migrate/preview` | 必需 + **信封** | `{source, path?, target?, sweep_all?}` → 派生候选地址 + 只读查余额 + 算手续费/到账额，**不广播、不落盘** |
| `POST /api/admin/migrate` | 必需 + **信封** | `{source, target, path?, dry_run?, sweep_all?, confirm:true}` → 落 `data/migrate/{job_id}.task.json` 交给 watchdog。**无存活 watchdog 时 409** |
| `GET /api/admin/migrate` | 必需 | 任务列表（**白名单投影**，返回体里没有私钥）+ `dir` + `watchdog` |
| `POST /api/merge-btcpuzzle-info` | 必需 | 把外部 pool（btcpuzzle.info）已扫区间并入工作库。三种形式：`{range_hex}` / `{start_hex,end_hex}` / `{start_hex,count}`；可选 `npub` 把本次并入的 keys 记给该 client；`dry_run` 只解析不写库，见 §6.9 |
| `POST /api/admin/restart` | 必需 | `{confirm, force?}` → **无存活 watchdog 时 409**；否则 200 → 约 1 秒后向自身发 SIGTERM |

「必需 + 信封」= 除了管理 cookie，请求体还必须是 v2 加密信封（`{pubkey, enc}`）且信封
公钥是**存活的管理员临时身份**。明文 POST 在这一层直接 403——私钥因此不必明文过网，
而"刷新页面丢了内存私钥"等价于"密码失效"（§6.1）。

管理凭证的传递有两条路，后端**先看 header 再看 cookie**：

- `X-Admin-Token: <hash>`（前端显式带，dev 走 Vite 代理也稳）
- `Cookie: lanhub_admin=<hash>`（浏览器同源自动带）

两条路拿到的是同一个第一层 hash（见下节）。

管理页面是 `http://<hub-ip>:42069/admin`——**导航栏里没有入口**（`App.vue` 不加链接），
只认这条直链；未登录时整页空白，只有一个密码输入框和确认按钮。生产环境由
`main.py` 的 SPA 回退兜住，无需后端改动。

---

## 2. 两层哈希：第一层是令牌，第二层才是密码哈希

这是整个设计里唯一需要想清楚的地方。

```
浏览器：  SHA-512(密码明文)  ──HTTP──▶  hub  ──▶  与 aph 比对
                                                 aph = scrypt(SHA-512(密码))
```

### 第一层（浏览器 → hub）：`SHA-512(明文)`

**这一层不是密码哈希，是令牌铸币。** 它一旦发出去**它就是凭证本身**——谁抓到谁能
原样重放。所以：

- 把这一层换成 PBKDF2/Argon2 之类**毫无意义**：客户端算完照样发同一个字符串，
  强度不归我们管，攻击者直接重放就是了。
- 它解决的只是"明文密码不要在局域网上裸奔、不要进 hub 的访问日志"。

**为什么不用 `crypto.subtle.digest('SHA-512', …)`**：`crypto.subtle` 只在
**secure context**（https / localhost）里存在。管理页恰恰常是从另一台 PC 经
`http://192.168.x.x:42069/admin` 打开的——那里 `crypto.subtle` 是 `undefined`，
调用直接抛异常。所以前端用 `@noble/hashes` 的纯 JS `sha512`
（`frontend/src/views/Admin.vue`，`webx/keys.ts` 早已在用同一个包的 sha256/ripemd160，
零新增依赖）。

### 第二层（服务端 `F`，存在 `admin.json` 里的 `aph`）

因为第一层是公开的、可离线重算的，`aph` 的安全性**全押在这一层**上：拿到
`data/admin.json` 的人可以对每个候选密码算 `F(SHA-512(guess))` 来比对。

**`F` = scrypt**（`hashlib.scrypt`，stdlib、零新依赖）：

```
scrypt  n = 2^15 (32768),  r = 8,  p = 1,  dklen = 32
        ⇒ 每次猜测 ~30–60 ms + 32 MiB 内存
```

对照：若 `F` 是快哈希（再套一层 SHA-512 / SHA3 / 低轮 PBKDF2），GPU 按 10⁹–10¹⁰ 次/秒
爆破，一个人类记得住的密码几分钟就没了。次选是 Argon2id（`argon2-cffi`），强度略好，
但要多一个 C 扩展依赖，不值得。

⚠️ `maxmem` **必须显式抬到 64 MiB**：默认 32 MiB 正好卡在 `128*n*r` 的边界上，会直接
抛 `ValueError`（`adminauth._maxmem`）。

### 存储格式

自描述串，便于日后调参而不破坏旧文件：

```json
{"aph": "scrypt$n=32768,r=8,p=1$<salt_b64>$<dk_b64>"}
```

参数**只写 `n=`，但读的时候也认 `ln=`**（= log2(n)，MCF/passlib 那类串的拼法；
`ln=15` 与 `n=32768` 是同一件事，只是拼写不同）——这样别人工具给的串能直接粘进
`admin.json`，不必手工换算。两者同时写且互相矛盾时按畸形处理（`_parse` 返回 None，
**不静默挑一个**；那种文件是坏的，猜一个只会让人对着 401 查半天）。**只认不写**：
`stash()` 产出的永远是 `n=`，宽容解析是为了少一次手工换算，不是多一种自家格式。
`ln` 的合法范围先卡在 `_MAX_LN`（= 20）**再**移位——`1 << 10**9` 会真的去分配
127 MB（实测 9 ms），而 `_LIMITS` 防的就是这种被改坏的文件。

**salt/dk 的 base64 不带 `=` padding 也认**（同上：别人工具的 ab64/passlib 串直接粘）。
16 字节 salt 应写 24 个字符、32 字节 dk 应写 44 个，没补时会短 2 和 1 个——补 `=` 纯粹是
传输层补齐，解出的字节完全一样，容忍它没有歧义；长度本身不合法（`% 4 == 1`）照样拒。
`_b64` 用 `urlsafe_b64decode`，顺带把标准字母表 `+`/`/` 也吃了（它只翻 `-`/`_`）。
同样**只认不写**：`stash()` 永远写带 padding 的规范写法。

文件是 **`backend/data/admin.json`**（`config.ADMIN_FILE`），**不写进
`backend/config.toml`**——那个文件被 git 跟踪，哈希写进去会跟着提交推送。同
`identity.json` 待遇：`0600`、gitignored、操作者手放。

**文件不存在或 `aph` 为空 = 管理功能整体关闭**（同 `[btc] vault` 的"非空即开启"规矩）：
`/api/auth-admin` 与 `/api/admin/*` 一律 503。env `LANHUB_APH` 可直给（测试/CI 用），
优先于文件。

### 设置密码

```bash
cd backend && .venv/bin/python -m app.adminauth set     # getpass 两次确认 → 写 0600
cd backend && .venv/bin/python -m app.adminauth check   # "我粘贴对了吗"
```

`set` 走的是与浏览器完全相同的第一层函数（`adminauth.client_hash`），所以改密码后
两边算出的值必然一致。

---

## 3. 威胁模型（诚实边界）

这套东西保护的是"局域网里知道 hub 地址、但没有密码的人不能重启你的 hub / 看你的运行
状态"。**它不是**一个能扛住中间人的认证方案：

1. **明文 HTTP 上，那串 hash 就是密码。** 局域网里能抓包的人拿到它就能在 30 分钟内
   重放。而且**服务端判不了它的"年龄"**——cookie 的 `Max-Age` 只是浏览器不再发送，
   不是服务端失效；`admin_guard` 每次都是重新做一次 scrypt 比对，答"对/错"，不看时间。
   想真正收口只能上 TLS（或把管理页限制在 hub 本机 `127.0.0.1` 访问）。
2. **cookie 不是 `HttpOnly`**：前端要读它回填 `X-Admin-Token`，登录时也是前端自己写
   的。它保护的是一台已经跑着 hub 前端代码的浏览器，不是防 XSS 的边界。
3. **cookie 不带 `Secure`**：带的话浏览器在 `http://` 下根本不存它，管理页就直接用不
   了了。
4. **限流是必需品，不是锦上添花。** 局域网上这个 hash 就是凭证，不限流等于给任何人
   无限次猜密码的机会。`adminauth` 的内存限流：同一 IP 窗口（300s）内 5 次失败 →
   冷却 60s → 429（带 `Retry-After`）。登录成功即清空计数。限流按 IP 分开；内存态、
   不落库，重启即清零（同 `ranges.py` / `metrics.py` 的规矩）。
5. **改密码会让所有已发出的凭证立刻作废**（它们比对的是旧 `aph`）。没有"注销所有
   会话"之外的手段——本来也只有这一种。
6. **迁移的私钥不会被上面这些弱点连累。** 管理 token 是可重放的（第 1 条），但**迁移
   请求还要过一道 v2 信封**：攻击者拿到 cookie 也发不出一个 hub 解得开的迁移请求，
   因为他没有那把内存私钥（它只在操作者浏览器的 JS 变量里，30 分钟后随页面一起消失）。
   换句话说：**拿到管理 token ⇒ 能重启 hub、能看状态；拿到 token 但没有那把内存私钥
   ⇒ 搬不走一个 sat**。这是"迁移为什么不复用 cookie 一层闸"的全部理由。
7. **但这层保护只覆盖迁移，不覆盖别的管理动作**——重启、看状态仍然只靠那串 hash。
   而且它挡的是"抓包重放"，不是"抓到密码本身"（抓到密码的人可以直接自己登录、当场
   生成一把身份密钥）。想真正收口仍然是上 TLS。
8. **私钥在浏览器内存里的存活边界**：从输密码到关页面/TTL 到期。这段窗口内，能读到
   那个页面的 JS 上下文的东西（XSS、恶意扩展、共享屏幕）就能读走私钥。它**不落**
   localStorage / sessionStorage / cookie，刷新即失效；服务端也只留 30 分钟。

---

## 4. 重启：为什么用 SIGTERM，以及为什么要有 409 那道闸

```
POST /api/admin/restart {confirm:true}
   ├─ 无存活 watchdog（data/watchdog.pid 不存在 / 进程已死）且没 force → 409（拒）
   └─ 否则 → 200 {"ok", "pid", "watchdog_pid", "note"}
              └─ 后台线程 sleep(1) → os.kill(getpid(), SIGTERM)
                   └─ uvicorn 的信号处理器 → 优雅关闭（lifespan 收尾、连接排空）
                        └─ watchdog 的健康检查发现 hub 不在 → 重新拉起
```

- **SIGTERM 而不是 `os._exit`**：uvicorn 在 `uvicorn.run()` 里装了信号处理器，SIGTERM
  会走优雅关闭。`os._exit` 是硬杀，会跳过 lifespan 的收尾（hub.db 连接、后台回收任务
  都来不及收）。
- **延迟 1 秒**是给 HTTP 响应留出写回浏览器的时间——先答"好的"，再自杀。
- **没有存活 watchdog 就拒绝（409）**，这是端点的主要价值：没有 watchdog 时重启 =
  hub 静默地永久停机。`data/watchdog.pid` 是唯一能证明"我死后有人管我"的证据。
  操作者知道自己在干什么时用 `{"force": true}` 越过（管理页在这种情况下会先弹一个
  更重的 confirm，然后走 force 路径）。
- **不需要"扫币在飞就拒绝"的闸**：扫币已经整体搬进 watchdog 了，重启 hub 不影响它。
  这正是重构掉那个闸的原因。
- 测试里 `routes._request_exit` **必须被 monkeypatch**——真发出去就是测试进程自己收到
  SIGTERM。

---

## 5. 全局终止：远程叫停所有 client（2026-10）

场景：btcpuzzle 等外部平台已经算出私钥、资产已被转走，lanhub 再跑没有意义；而管理员
可能**不在 hub 电脑旁边**。管理页的「终止所有 client」就是远程叫停全场的开关。

**与"命中 solved"严格分开**：终止不代表 puzzle 解出来了——`meta.solved`（win 记录文件）
保持原样，不误报命中、不触发命中铃声。终止只是"别再扫了"。

### 状态文件

```
POST /api/admin/terminate {confirm:true, reason?}
  └─ 原子写 data/terminated.json（0600，tmp + fsync + os.replace）
       └─ 文件存在 = 已终止；hub 重启 / watchdog 拉回后仍然生效
POST /api/admin/resume {confirm:true}
  └─ 删除 data/terminated.json → 下一次 claim 立刻恢复派活（不重启 hub）
```

记录内容：`version`、`code: "TERMINATED"`、`puzzle_number`、`at`（UTC ISO8601）、
`reason`（管理页可填，≤500 字符）、`actor_ip`。**幂等**：已终止时重复点按钮不覆盖
第一次的 `at`/`reason`（"谁在什么时候按下的"不被误触改写），响应里 `created: false`。

为什么是文件而不是 hub.db 的表：这是一份**运维开关**，与 `admin.json` /
`watchdog.pid` / `identity.json` 同级——gitignored、0600、手工 `rm` 就是最后手段；
不引入 schema/迁移，也绝不碰工作库。配置键 `[admin] termination_file`（env
`LANHUB_TERMINATION_FILE`），默认 `data/terminated.json`。

**fail-closed**：文件存在但读不了 / 不是 JSON 对象 → **仍按已终止**处理
（`termination.corrupt: true`，`reason` 写明损坏原因）。绝不因为一份坏文件就把全队
重新放出去扫。

### 广播（三种客户端，三条路）

| 端点 | 终止时的响应 | 为什么 |
|---|---|---|
| `GET /api/status` | **HTTP 200** + `terminated: true` / `termination` / `code` | 仪表盘据此显示红色横幅；旧客户端/网关把它当普通状态，轮询不受影响 |
| `POST /api/chunks/claim` / `heartbeat` | `solved: true` + `terminated: true` + `code` | **旧 Rust client 只认 `solved`**——这是唯一可靠的向后兼容停止信号；新客户端看 `terminated`/`code` 区分"真命中"与"管理员终止"。心跳在校验 lease **之前**短路，lease 已被回收的 client 也能收到 |
| `POST /api/claim-range` / `heartbeat-range` | **HTTP 410 Gone** + `code` | 直扫客户端不走 chunk、拿不到心跳，只能靠错误码拦下 |

在跑的 worker 最迟下一次心跳（≤30s）就停。WebX 浏览器 worker 同样在 claim/heartbeat/
status 三处检查 `terminated`（`frontend/src/webx/worker.ts`）。

**为什么不杀 hub、不杀 watchdog**：管理员还要靠它们看状态、点「恢复运行」；进程一死
远程就再也够不着了。`/api/win`（迟到的私钥仍然值得落盘）、已认领 chunk 的
done/release、扫币与迁移都照常可用——终止只拦"新任务/续租"，不丢已有成果。

### 操作

1. `/admin` 登录 → 「终止」面板填原因（可选）→「终止所有 client」→ 浏览器 confirm。
   已终止时面板变成红色横幅（显示时间/原因/来源 IP）+「恢复运行」。
2. 确认已停：状态页出现「⏹ 已远程终止所有 client」横幅；client 日志里出现
   「hub 已终止所有 client」/收到 `solved: true`。
3. 恢复：点「恢复运行」（或 `rm backend/data/terminated.json`）。**已停掉的 client
   进程不会自己回来**——hub 只负责派活，客户端要自行重新启动。

日志：终止/恢复都写 `hub.log`（`admin: **已终止所有 client** …` /
`admin: 已解除全局终止，恢复派活`）；hub 启动时若终止生效中，会打一条醒目提示。

---

## 6. 迁移：把一把私钥的 BTC 转到目标地址

与扫币（§7.A）并行的**第二条资金路径**。扫币是"命中谜题后自动把奖金转到写死的
`[btc] vault`"，迁移是"操作者手工把手上任意一把私钥的余额转到他指定的地址"。
两者共用 `sweep.py` 里同一个 `spend_address()`（同一条费率纪律、同一个边际成本过滤、
同一个 `MAX_STANDARD_INPUTS` 截断、同样 `SEQUENCE_FINAL` 不 signal RBF）——复制一份
必然漂移，而漂移的代价是钱。

```
浏览器 /admin 「迁移」tab
  1. 输管理密码 → adminAuth 当场生成一把内存 secp256k1 密钥
  2. POST /api/auth-admin {hash, pubkey}         ← 铸 cookie + 登记这份身份（TTL 1800s）
  3. hub 回 {ok, expires_in, pubkey, auth}       ← auth = v1 ECIES 信封（内含 hub 公钥）
  4. 浏览器用内存私钥解开 → 学到 hub 公钥（TOFU）
  ─────────────────────────────────────────────────────────────────
  5. POST /api/admin/migrate/preview  {pubkey, enc}   ← v2 静态信封
  6. POST /api/admin/migrate          {pubkey, enc}
       └─ 闸：信封身份存活 / confirm / 解析 source+path / 目标白名单 /
              target ∉ 候选地址 / 有存活 watchdog
       └─ 写 data/migrate/{job_id}.task.json（0600，tmp+fsync+replace）
  ─────────────────────────────────────────────────────────────────
  7. watchdog（约 1s 内）拾取 → 派生 → 查余额 → 构造签名
       · 广播前**先**落 `broadcasting` + txid + raw_hex（"结果未知"时刻的抓手）
       · 逐候选各发一笔 → 落终态结果 → 把 task 里的 source 抹成 <shredded>
```

### 6.1 身份：为什么不是第二个 cookie

**私钥比密码更糟**：密码泄露改一次就完了，私钥泄露不可撤销——而且在它被搬走之前，
谁拿到谁就能把源地址扫空。而管理页跑在明文 HTTP 上（§3 第 1 条：那串 hash 本身就是
可重放的凭证），明文 POST 一把私钥等于把它广播给整个局域网。

所以复用 client ↔ hub 的 **v2 静态信道信封**（`docs/remote-api.md` §20）：一对
(client, hub) 共享 `K = SHA-256(x(ECDH(...)))`，AES-256-GCM，aad 绑定发送方。但管理页
没有身份文件，于是**在登录那一刻当场生成一把**，公钥随密码 hash 一起发上去，hub 把它
登记成**存活的管理员临时身份**（`adminauth` 的内存登记表，TTL 跟着 cookie = 1800s，
重启清零——同 `_failures` / `ranges.py` / `metrics.py` 的规矩）。

由此得到两个性质，都是"结构性"的而不是靠开关：

- **明文请求根本走不到端点**：`transport.WireMiddleware` 解包成功才会给
  `request.state.wire_client_pub` 赋值，`/api/admin/migrate*` 要求它非空 → 明文
  一律 403（"请重新输入管理密码"）。
- **私钥丢失/失效 ⇔ 密码失效**：刷新页面 → 那把内存密钥没了 → 迁移 tab 整块置灰，
  要重新输密码；TTL 到期同理。这是用户定的语义，也让"不落盘"这条铁律自动成立。

登记表的路由判据是**按路径**选的（`wire.accepts_for`）：`/api/admin/*` 认管理员身份，
其余仍认 `clients` 表已登记的 client ——**worker 那条路一个字节都没变**
（`test_wire.py` 34 项原样全绿）。

### 6.2 目标地址白名单（这条会烧钱）

`bitcoin.address_to_script` 接受 witness v1..v16 且 program 2..40 字节——那是**合法
scriptPubKey 但没有任何已知方案能花**。vault 是配置期一次性的风险；迁移的 target 是
每单手打的，一个 `bc1z…` 笔误或恶意提交就把币**永久销毁**。所以：

**允许** P2PKH / P2SH / P2WPKH(v0,20) / P2TR(v1,32)；**拒绝** witver ≥ 2 与 P2WSH(v0,32)。
hub 提交时校验一次（快速反馈），migrator 构造前再校验一次（纵深防御）。
`require_mainnet` 保持开启。

顺带一条同类的闸：**target 不能等于源私钥派生出的任一地址**——那只是白烧手续费。

### 6.3 消歧：遍历**所有**有余额的候选（含 P2WPKH）

hex 私钥不带压缩标志，`derive_candidates_ex` 给出**三条**候选：

| 候选 | 形态 | 单输入体积 |
|---|---|---|
| P2PKH 压缩 | `1…` | 148 vB |
| **P2WPKH 压缩** | `bc1q…` | **68 vB** |
| P2PKH 未压缩 | `1…` | 148 vB |

后两者与第一条来自**同一个公钥**的两/三种序列化，所以"P2PKH 上没币、P2WPKH 上有"
是完全正常的。谜题路径靠 `== meta.target` 选，迁移没有 target 可比 —— 所以**逐个候选
查余额，每个有余额的各发一笔**。"取第一个有余额的"就收工是错的：任一候选被静默丢下，
而它的私钥同样已经暴露。压缩 WIF / xprv 自带压缩标志 → 2 条候选（P2PKH + P2WPKH）；
未压缩 WIF → 1 条（**未压缩公钥不产出 P2WPKH 候选**：witness 里放 65 字节公钥违反
`SCRIPT_VERIFY_WITNESS_PUBKEYTYPE`，节点直接拒收）。

**逐候选计价**是这里的钱上的要害：门槛（`sweep._select_utxos`）、手续费
（`bitcoin.estimate_vsize`）、标准交易输入数上限（`max_standard_inputs`）都按**该候选
自己的** `input_vsize` 走。拿 148 vB 去给 segwit 候选算，手续费会虚高约 2.2 倍、
`spendable − fee` 可能跌破 dust，把一个本该搬的地址报成 `below_dust`——**预览撒谎**，
而操作者会据此认为"币搬不动"。

三条派生地址都没余额 → `no-funds`，`detail` 里点名**唯一仍不支持的源地址形态**：
**嵌套 segwit（P2SH-P2WPKH，`3…`）**。币若在那上面，先把私钥导进一个支持它的钱包
转出来。这条提示是"派生地址集合有限"这个范围决定的**可发现失败**，必须一眼看懂，
否则操作者会以为"这把钥匙是空的"。

另注：**空候选不是失败**。任务级 status 的合成规则是"真失败压倒一切 → 有搬动就报成功
→ 一个都没搬动才轮到 `no-funds`"（`migrate._rollup`）。把空候选当失败会让**每一次成功
的迁移都报成 `no-funds`**——而 hex 私钥只在一个地址上有币是常态，引入 P2WPKH 后更是
3 条里 2 条空。

这条规则**只读执行明细**，不接受任何预览期的输入。曾经它多一个"预览快照说过有钱吗"的
参数并在开头短路，那是错的：任务文件里**缺**某条候选的快照时（升级前建的任务只有 2 条
P2PKH 快照，升级后现场派生出 3 条）这个参数是假，于是一笔**真的广播成功**的交易被报成
`no-funds`、结论里贴"所有候选地址都没有余额"，而 `error` 也会被吞成"没币"。判断"这单成
没成"只能看执行时发生了什么。

### 6.4 任务通道：shred 而不是删除

```
data/migrate/{job_id}.task.json    hub 创建，之后**只有 watchdog 动它**（单写者）
data/migrate/{job_id}.result.json  结果，自包含，**绝不含私钥**
```

`job_id = secrets.token_hex(8)`（不是时间戳——同秒会撞名）。执行完（无论成败）watchdog
把 task 里的 `source` **就地抹成 `<shredded>` 哨兵值，不删文件**：

> 删掉 task 文件后，"跑之前崩了（钥还在，该重跑）"与"跑了但 result 丢了（重跑会重复
> 广播）"**无法区分**。而重跑不保证幂等——确定性排序 + RFC6979 只在**费率也相同**时
> 才给出逐字节相同的交易，费率漂了就会对同一批 UTXO 签出**另一笔合法交易**（自我冲突）。

shred 一举两得：私钥从盘上消失（原目的），任务的存在性仍可审计，而且**"source 是
哨兵值"本身就是不可逆的重放闸**——migrator 见到它只写一条 `unverifiable`，绝不执行。

状态机（`watchdog.Migrator.tick`，**不短路于 `[btc] vault`**——迁移与 vault 无关）：

| task | result | 动作 |
|---|---|---|
| `<shredded>` | 任意 | 永不执行（没有 result 就写一条 `unverifiable`） |
| live | 不存在 | 执行；**先**写 `broadcasting`+txid+raw_hex → 广播 → 写终态 → shred |
| live | 结论性 | 直接 shred，不执行（崩在"写完 result"与"shred"之间） |
| live | 可重试，attempts < 预算 | 退避重试，**保留私钥** |
| live | 可重试，预算耗尽 | 写终态失败 + shred |

- **attempts 计数持久化在 task 文件里**（原子改写），不是内存——否则 watchdog 一重启
  重试预算就重置，失败的 job 无限循环。
- **`broadcasting` 先于广播落盘**：这是"结果未知"时刻运维唯一的抓手（txid 去链上查、
  `raw_hex` 可原样重播）。
- **幂等**：提交时若已存在同 `候选地址集 + target` 的未 shred 任务 → 拒绝（双击/重试
  会造第二个 job，两个 job 在同一跳被拾取会产出自我冲突的两笔交易）。
- 清理孤儿：`python3 -m app.migrate --shred-orphans`（比如 result 早就写完了但 watchdog
  正好死在 shred 之前）。hub 启动时若发现有未执行的迁移任务又没有存活 watchdog，
  lifespan 会点名报出来。

### 6.5 预览里为什么有一次只读网络请求

**这是对"扫币不在 hub 进程里跑"那条铁律的有意例外。** 铁律的实质是"广播 + 落记录必须
原子"（hub 一重启就把在飞的广播杀掉，最坏是钱走了而没有任何痕迹），**不是"hub 不许发
HTTP"**。预览只有只读 GET（查 UTXO / 估费率），没有任何不可逆副作用，而它消除的是
"派生路径写错 ⇒ 以为这把钥匙是空的"这一整类失败——不预览的话，操作者提交之后才知道
派生出来的地址是什么。

预览与执行**同一套口径**（同样的 `_select_utxos` 边际过滤、同样的输入数截断、同样的
vsize 公式、同样的 `min_confirmations=1`），所以预览不会骗人：已确认余额、预计手续费、
**预计到账额**、**留在源地址的零头**都列出来。逐候选的 `input_vsize` / `min_utxo_sats`
也一并返回（前端按候选显示），因为 P2PKH 与 P2WPKH 这两套数字差一倍多。
**不要把预览"顺手"改成也广播。**

### 6.6 费率

沿用扫币的抢跑参数（`[btc] fee_target_blocks=1` / `min_fee_rate=100` / `fee_margin=1.5`），
没有迁移专用旋钮。这笔没有找零输出、不能 CPFP、发出去换不掉——所以预览里把手续费与
到账额摆在按"执行"之前。

**演练默认勾选**：`dry_run=true` 时 watchdog 走完派生/查余额/构造签名并落结果，但
**一笔都不广播**。注意 `BTC_SWEEP_DRY_RUN` 是**扫币专用**的演练开关，迁移**不认它**
（`effective_dry_run` 由调用方算好传进 `spend_address`）——否则迁移传 `dry_run=false`
会被那个环境变量静默变成演练，而操作者以为币搬走了。

### 6.7 明确没做

- **没有迁移专用的铃声**：迁移是操作者盯着屏幕的交互式操作，结果有任务列表可看。
  铃声留给"谜题命中 / 钱没搬走"这类无人值守场景（`alerts.py`）。
- **不支持嵌套 segwit（P2SH-P2WPKH，`3…`）作为源地址**——`3…` 作为**目标**是允许的
  （§6.2 白名单），作为源不派生。没币时的 `detail` 会点名它是唯一不支持的形态（§6.3）。
- **不产出未压缩公钥的 P2WPKH 候选**：witness 里 65 字节公钥非标准，节点拒收。

### 6.8 升级前建的任务文件（一次性的口径差异）
`2026-10` 引入 P2WPKH 源地址**之前**建好、但还没被 shred 的任务文件里，`candidates`
只有 **2 条** P2PKH；升级后同一把私钥派生 **3 条**。影响两处，都只在这段窗口内：

1. **幂等判据是按地址集合比的**（§6.4）——2 条 ≠ 3 条 ⇒ 升级前那个未完成的 job 挡不住
   新提交的同目标任务。理论上可造成同一批 UTXO 的两次提交（第二笔必被拒，但白烧一次
   广播、留一条 error 记录）。**运维动作**：升级前先看一眼 `python3 -m app.migrate --list`
   有无未完成的 job，有就先等它跑完或 `--shred-orphans` 清掉。
2. **执行时快照里缺席的候选**（P2WPKH 那条在旧快照里根本不存在）会被**现场探测**一次，
   而不是当成"没余额"——否则新出现的 P2WPKH 候选会被静默记成 `no-funds`，而币就在
   那儿。探测到没钱记平平的 `no-funds`（旧快照从没断言过它有钱，所以**不是**
   `already-moved`）。
- **没做 loopback 限制 / allow_cidrs**：信封已经解决了"明文过网"，再加网络位置限制是
  另一层且会牺牲异地操作。

---

## 6.9 btcpuzzle：把外部 pool 的进度并入工作库

管理页第三个 tab（`/admin` → 「btcpuzzle」）。部分 PC 在跑 btcpuzzle.info 的 pool，
任务成功后 pool 只回一个 **range 前缀**（例如 32-bit puzzle 上的 `3f4f`，含义是
`3f4f0000 ~ 3f4fffff` 全部扫过；p71 的前缀更长，界面不写死示例，以预览结果为准）。
让人自己补零算绝对 key 很容易错一位，所以展开逻辑内置在 hub
（`PuzzleService.resolve_merge_range`），界面只负责收集输入：

- **range 前缀**（btcpuzzle 风格）：宽度按当前工作库的 key 宽度自动展开（p71 ⇒ 18 位、
  32-bit puzzle ⇒ 8 位）。`0x` 前缀、大小写都认。
- **start + end**：绝对 key，`end` 独占。
- **start + count**：从 start 起覆盖 count 个 key。

三种形式都归一化成 `[start, end)` 后走同一个 `PuzzleService.merge_btcpuzzle`（语义见
`docs/remote-api.md` §18）：整块被盖住 → finished；只盖头/尾 → 推进 current / 收缩
end；中部 → 拆两片；running chunk 释放 lease。**拆片**（产生新行）的 chunk 同名清掉
`chunk_claims` 认领快照——快照与新行重叠，否则之后 rollback 会把刚并入的区间「复活」
成第二份 pending；单纯边缘截断保留快照，rollback 仍可撤销多报的进度。管理端
`/api/split` 拆片也做同样的清理。

**操作流程是两段式**：先「预览区间」（`dry_run: true`，只解析不写库），界面显示 hub
算出的绝对起止 key、key 数与实际采用的形式；核对无误后「确认合并」才可点。合并不可
撤销，这一步是唯一的人工核对点。合并完成后显示本次统计（完成/截断/拆分/释放租约/
跳过），状态页与首页完成度在下次刷新时更新。

**可选记账（client npub）**：外部 pool 的活是某台 client 干的，输入框可填它的
`npub1…`（或 64 位 hex）。hub 会校验它是**已登记 client**（clients 表有行；未登记/格式
错在预览阶段就 400，不会出现「并进去了但没记账」）。真合并成功后，把**本次实际并入
工作库的 keys**（`keys_scanned`，不是 range 全宽）累进该 client 的 `total_keys`
（`clients.record_merged`，与 pow verified / heartbeat 弱累计同一本账），首页 PC 卡片上
的「累计 N keys」芯片随之增长；预览与结果面板都会回显解析后的记账对象
（昵称/缩写 npub），便于确认填对了人。重复并入同一区间时 `keys_scanned = 0`，账本
不双计。留空 = 只合并不记账（旧行为）。

**权限**：`/api/merge-btcpuzzle-info` 现在挂着 `adminauth.AdminGuard`——与其它管理端点
同一套凭证（`X-Admin-Token` 头或 `lanhub_admin` cookie）。此前无鉴权，任何能访问 hub
的机器都能改工作库进度；现在**只有持有管理密码的浏览器/脚本能 merge**。外部 pool
客户端（如 `vanity_worker_bpi.py`）因此会收到 401/503 —— 它原有的回退是把待合并区间
写成 `HUB_MERGE_<hex>.txt` 留着人工处理，正好与"暂只允许 admin"一致；若要恢复自动
合并，得让它带上管理凭证（当前刻意不做）。

---

## 7. watchdog 运维手册

```bash
cd backend && .venv/bin/python -m app.watchdog                  # 扫币 + 监护 hub
cd backend && .venv/bin/python -m app.watchdog --no-supervise   # 只扫币，不管 hub 进程
cd backend && .venv/bin/python -m app.watchdog --once -v        # 只跑一轮（排查）
```

主循环 1 秒一跳，同时干两件事。

### A. 扫币

- 扫 `data/` 下匹配 `{puzzle}_{stamp}_key.txt` 的文件（`win.all_key_files`），复用
  `sweep.key_from_file` 解析私钥，`target` 走**只读连接**
  （`file:{path}?mode=ro`）读 `meta`——守住"hub 是唯一写者"铁律，watchdog 一个字节都
  不写工作库（连 `PRAGMA journal_mode=WAL` 都不执行）。
- **去重靠既有记录，不引入新状态文件**：启动时先扫一遍已有的
  `{puzzle}_{stamp}[_n]_sweep.txt`，把**结论性** status 的 puzzle 记为已处理。
  `error` / `no-funds` 属可重试类（网络抖动、刚广播还没传播到上游节点），退避
  2s / 8s / 30s 最多重试 `[watchdog] sweep_retries`（默认 3）次，用完才放弃。
  → watchdog 重启不会重扫（重启安全）。
- 非本 puzzle 的旧 key 文件**绝不扫**（它的 target 不在当前 `meta` 里，`sweep` 的闸 1
  "派生地址必须 == meta.target"没法做）——只警告一次，留给运维
  `python3 -m app.sweep --key-file … --target …`。
- 每次终局扫完，按 `sweep.ALERT_STATUSES`（below-min / dust / no-funds / error /
  inputs-spent / key-mismatch / bad-vault，**不含 no-key**）调
  `alerts.sweep_not_moved`——"钱没搬走"的第二声铃（不同音色 + 抢占，见 `alerts.py`）。

### B. 监护 hub

- **存活判据**：`GET http://127.0.0.1:<port>/api/health`（2s 超时）。
- **拉起条件**：健康检查连续失败 ≥ `[watchdog] down_threshold`（默认 2）跳 **且端口
  可以 bind**。第二个条件是关键：uvicorn 在 `Server.run()` 之前就 `bind_socket()`
  （`uvicorn.main.run()` 里），所以"端口被占"⇒ 已有 hub 正在监听**或正在启动**，绝不能
  重复拉起。`SO_REUSEADDR` 不允许抢占活动 listener，判定可靠。
- **退避**：连续失败时按 `min(2^n, 60)` 秒退避。没有退避的话，hub 起不来（工作库缺失
  之类，进程秒退、端口随即释放）就会变成 1 秒一次的无限重启风暴，日志被刷爆。
- 连续 `[watchdog] max_attempts`（默认 5）次仍未健康 → **停止自动拉起**并大声记日志；
  hub 一旦恢复健康，监护自动复位。
- 拉起的 hub 的 stdout/stderr 追加到 `data/hub.log`。**不继承 watchdog 的终端**：半夜
  崩溃重启时那个终端可能早关了，往继承来的 fd 写会 EPIPE 把刚起来的 hub 直接弄死——
  恰恰在最需要它活着的时候。
- **PID 文件 `data/watchdog.pid`**：`O_EXCL` 独占创建 + 存活检查，防两个 watchdog 并存；
  干净退出时删除。
- 退出时把拉起的 hub 一起带走（`Supervisor.shutdown`），不留孤儿。

### C. 常用操作

- **停 hub（临时维护）**：先停 watchdog，再停 hub。反过来 watchdog 会在 2 秒内把它拉
  回来。想只停 hub 不停扫币，用 `--no-supervise` 起 watchdog。
- **看 hub 的输出**：`tail -f data/hub.log`。
- **看 watchdog 自己的输出**：`tail -f data/watchdog.log`——扫币接手与结果、hub
  拉起/退避/放弃、迁移任务执行都在这里。**这个文件是启动命令重定向出来的，不是
  watchdog 打开的**（它只往 stdout/stderr 写）：手工跑就
  `nohup … -m app.watchdog >> data/watchdog.log 2>&1 &`（加 `nohup` + `&` 才不会被
  那个终端带走），上 launchd 则由 plist 的 `Standard*Path` 接管同一件事。所以位置
  由**谁启动**决定，别指望配置键——`[watchdog] hub_log` 管的是它拉起的 **hub** 的
  输出，不是它自己的。
- **hub 起不来**：看 `data/hub.log` 与 `data/watchdog.log`。常见原因是工作库缺失
  （`verify_worklist()` 拦下）和端口被别的进程占了。
- **诊断**：`python3 -m app.watchdog --once -v`（跑一轮就退出，不留在后台）。

### D. 开机自启（launchd，macOS）

**先手工跑，需要常驻再上这个。** 模板（`~/Library/LaunchAgents/com.lanhub.watchdog.plist`，
把 `REPLACE_ME` 换成仓库绝对路径）：

```xml
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN"
  "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.lanhub.watchdog</string>
  <key>ProgramArguments</key>
  <array>
    <string>REPLACE_ME/backend/.venv/bin/python</string>
    <string>-m</string><string>app.watchdog</string>
  </array>
  <key>WorkingDirectory</key><string>REPLACE_ME/backend</string>
  <!-- watchdog 退出（崩溃/被 kill）就重启它。它自己管 hub，所以 hub 不需要单独的 plist -->
  <key>KeepAlive</key><true/>
  <key>RunAtLoad</key><true/>
  <!-- 两个键指同一个文件：与 data/hub.log 的口径一致（一个进程一份日志，
       手工跑时那条 nohup 重定向用的也是这个名字） -->
  <key>StandardOutPath</key><string>REPLACE_ME/backend/data/watchdog.log</string>
  <key>StandardErrorPath</key><string>REPLACE_ME/backend/data/watchdog.log</string>
</dict>
</plist>
```

```bash
launchctl load -w ~/Library/LaunchAgents/com.lanhub.watchdog.plist
launchctl list | grep lanhub          # 看状态
launchctl unload -w ~/Library/LaunchAgents/com.lanhub.watchdog.plist   # 卸载
```

⚠️ 上了 launchd 之后，"停 hub 做维护"必须走 `launchctl unload`，否则 launchd 会把
watchdog 拉回来、watchdog 再把 hub 拉回来。**不要**给 hub 单独写一个 `KeepAlive` 的
plist——那会和 watchdog 抢同一个 SQLite 工作库。

---

## 8. 配置

```toml
[admin]
admin_file = "data/admin.json"      # env LANHUB_ADMIN_FILE
termination_file = "data/terminated.json"   # env LANHUB_TERMINATION_FILE（§5）

[watchdog]
pid_file      = "data/watchdog.pid"
hub_log       = "data/hub.log"
interval_seconds  = 1
down_threshold    = 2
max_attempts      = 5
start_timeout     = 90
sweep_retries     = 3

[migrate]
dir     = "data/migrate"            # env LANHUB_MIGRATE_DIR
retries = 3                         # env LANHUB_MIGRATE_RETRIES
```

env 覆盖前缀 `LANHUB_WATCHDOG_*` / `LANHUB_MIGRATE_*`；`LANHUB_APH` 直给 `aph`（优先于
文件）。**迁移没有自己的费率配置**——它沿用 `[btc]` 那套（§6.6）。

**hub 启动时的两条告警**（`main.py` lifespan），都指向"有活该被自动干、但现在没人干"：

1. `[btc] vault` 已配但找不到存活的 watchdog → **命中不会自动扫币**。这是把扫币搬出
   hub 进程后唯一的退步点（早先它是 hub 内的线程，不存在"忘了启动"这回事）。
2. `data/migrate/` 下有未执行的迁移任务但没有存活 watchdog → **明文私钥正躺在盘上、
   也没人会执行它们**（`POST /api/admin/migrate` 自己会在没有 watchdog 时 409，所以
   正常路径上不会出现这种情况；这条是兜底给"提交后 watchdog 就死了"之类的场景）。

---

## 9. 测试

```bash
cd backend
.venv/bin/python scripts/test_admin.py        # 203 项：两层哈希/畸形 aph/限流/文件权限/管理路由/终止状态机/merge 路由
.venv/bin/python scripts/test_merge_btcpuzzle.py  #  78 项：三种区间形式/前缀展开/幂等/拆片清快照（截断保留）
.venv/bin/python scripts/test_watchdog.py     #  60 项：decide 判定/只读读库/去重/重试/响铃/端到端扫一次
.venv/bin/python scripts/test_migrate.py    # 184 项：BIP32 向量/目标白名单/预览口径/任务文件
                                            #        /Migrator 状态机/私钥不外泄/信封三条闸
.venv/bin/python scripts/test_sweep.py      # 回归：/api/win 不再扫币，只落 key 文件
```

`test_migrate.py` 的重点是**能真出错的那些点**：BIP-32 硬化与非硬化两条派生分支对着
spec 逐字符比对、私钥不进 422 响应体/不进任务列表/不进错误文案、明文请求 403、
shred 之后 tick 一次绝不执行、`BTC_SWEEP_DRY_RUN=True` 时迁移仍然真的广播（演练开关
是扫币专用的）、以及 `broadcasting` 记录确实早于广播落盘。

`test_admin.py` 全程**不向测试进程发 SIGTERM**（`routes._request_exit` 被换成记录器），
`test_watchdog.py` / `test_migrate.py` 全程**不联网**（`sweep.EsploraClient` 换成假
客户端，`test_migrate.py` 里是 `FakeEsplora`），三者都不碰 `backend/data/`。
