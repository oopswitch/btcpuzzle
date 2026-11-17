# 云端部署建议（草案，未定）

> 背景：为了让外网机器能加入 pool，考虑把 hub 部署到云端。
> 现状：`chunks` 上限 `MAX_CHUNKS = 1 << 24`（4096×4096，~16M 行，SQLite 约 1GB）；
> 若上云，考虑去掉上限。

## 结论：数据库不换，继续用 SQLite

架构是「hub 单写者 + schema 必须与 luckfind 字节级兼容」。换 PostgreSQL/MySQL 意味着：
重写 `backend/app/db.py` / `puzzle.py` 的数据层、放弃 `INSERT OR REPLACE` 与
`VACUUM INTO` 快照、Rust 端 schema 同步逻辑全要动——而并发上没有任何收益（本就只有一个写者）。
预算花在 VPS 上，而不是花在换数据库上。

## 去掉上限：可行，但需配套三件事

`MAX_CHUNKS = 1 << 24`（`backend/app/db.py::MAX_CHUNKS`，值本身来自 `config.MAX_CHUNKS`）。即使行数翻几十倍到 10GB+，
单台 NVMe 的 VPS 上 SQLite 完全扛得住——访问模式就是「一个写者 + 几个 worker 小请求」。

1. **两处上限要同步**：Rust `crates/luckfind/src/puzzle.rs` 里也有同一个 `2^24` 常量，
   去掉时要一起改。remote 模式下拆分逻辑在 hub，Rust 侧主要是防御性检查，但要确认无假设。
2. **finished 行要清理/归档**：拆分只增不减，去掉上限后若不删 finished，库会无限涨。
   删老 finished 行不改 schema，可以做。
3. **快照方式要换**：`VACUUM INTO` 在 1GB 时没问题，几十 GB 时每次全量拷贝（还要 2× 临时磁盘）。
   上云后用**云盘快照**（秒级、增量、便宜）或 `sqlite3 .backup` 流式备份。

## 托管数据库算账

- Neon / Supabase 免费档 0.5GB——现有 1GB 库已放不下。
- 付费档 Neon ~$19/mo、Supabase ~$25/mo，且都是全量 PG 迁移。
- Turso/libSQL 虽 SQLite 兼容，但后端用原生 `sqlite3` 模块（`busy_timeout`、`VACUUM INTO`、
  裸 SQL），得换客户端、行为有差异，迁移摩擦大；它擅长的「边缘读副本」这里用不上。

没有任何托管库在这个量级上比「VPS + SQLite」划算。

## 上云前必须先解决：无鉴权

`backend/app/routes.py` 当前**完全没有鉴权**：`claim`/`heartbeat`/`done`/`release`/
`rollback`/`win` 全裸奔。公网暴露后：

- 任何人可 `POST /api/win` 伪造私钥抢第一，真实命中被 `O_CREAT|O_EXCL` 拒掉，
  puzzle 停在 solved 但无真私钥；
- 任何人可调 `POST /api/chunks/{id}/rollback`，撤销任意 worker 的进度和拆块；
- 去掉上限后 claim 无限发，能把磁盘撑爆。

最小改动方案：共享 token（`X-Api-Key` header），worker 侧普通 token，`rollback` 用单独 admin token。

## 部署方案

- **VPS 首选**：Hetzner Cloud CX22（2vCPU/4GB/40GB NVMe，~€4/mo，20TB 出流量）绰绰有余；
  零成本选 Oracle Cloud 免费 ARM（4 OCPU/24GB/200GB），但申请和保活有麻烦。
- **备选：不搬家（私有）**：若目标只是「让外网自己人的机器能用」，hub 留家里 +
  Tailscale/WireGuard 组网，零云成本、免 NAT 穿透，且天然解决鉴权（只有加入
  tailnet 的机器能访问）。外网 worker 跑 `--remote http://<tailnet-ip>:42069` 即可。
- **备选：不搬家（公网可达）**：hub 留家里 + Cloudflare Tunnel（`cloudflared`），
  免公网 IP/端口映射，Cloudflare 边缘把 `https://<域名>` 转发到 `localhost:42069`。
  命名隧道需域名托管在 Cloudflare：`cloudflared tunnel create` + `route dns` 后
  `run`，得稳定地址；临时演示可用 `cloudflared tunnel --url http://localhost:42069`
  拿随机 `*.trycloudflare.com`。外网 worker 跑 `--remote https://<域名>` 即可。
  **前置条件：必须先做鉴权**——隧道对全网开放，比 VPS 直接暴露还差一档（VPS 至少
  还有防火墙兜底），无鉴权上隧道等于裸奔（见上文「上云前必须先解决：无鉴权」）。

## 待定事项

- [ ] 是否上云（VPS vs Tailscale 留家）
- [ ] 是否去掉 `MAX_CHUNKS` 上限
- [ ] 鉴权方案（普通 token + rollback admin token）
- [ ] finished 行清理策略
- [ ] 快照/备份方案（云盘快照 or 流式 backup）
