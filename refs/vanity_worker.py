#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
vanity_worker.py — luckfind remote hub 的 VanitySearch.exe 驱动 worker

流程（按 docs/remote-protocol.md + docs/remote-api.md）:
  1. 启动 GET /api/status（失败每 2s 重试，上限 90s）
  1a. 身份门禁（identity.json 在才走，缺 → 明文匿名昵称运行，旧行为）：
      本目录 identity.json（LANHUB_IDENTITY_FILE 覆盖）存在 →
      POST /api/auth {pubkey, name: WORKER_ID}（hub 建 clients 行）→ 解开 hub 返回的
      v1 ECIES 信封拿 hub_pubkey **存内存**（不落盘）→ 干活 worker_id 改用本机 pubkey
      （WIRE_ID）→ **此后所有业务请求/响应走 v2 静态信道加解密**（http_json 统一处理，
      见 auth_register / AUTH_MODE）。文件缺失 → 明文匿名昵称（WIRE_ID = WORKER_ID）；
  2. POST /api/chunks/claim {worker_id: <pubkey>, count:1, capability:2^33}
     （capability = 每轮 GPU 碰撞 key 预算 = 2^GPU_ROTATE，hub 据此拆分 chunk 宽度；
      宁少报不跳号——见配置节 CAPABILITY）
     granted=0 → 查一次 /api/status：pending+running==0 → 全部扫完退出；否则 sleep 2s 重试
  3. 运行 VanitySearch.exe -gpu -gpuId {id} -t 0 -start {current_hex} -n {GPU_ROTATE} {TARGET_ADDRESS}
     （-t 0 = 跳过 CPU，只 GPU 碰撞；仅正向扫描 → 心跳始终带 current_hex）
     运行期间每 30s 心跳 {worker_id, current_hex, keys, rate} 维持 lease
  4. 运行结束:
     - exit 0（找到）: 从 stdout 解析 64-hex 私钥 → 保存密钥 → 打印私钥 →
       POST /api/win {worker_id, chunk_id, private_key?}（409 = 别人先命中，无妨）→
       整个 run 退出 0。**private_key 只在 auth 轨上行**（判据 = AUTH_MODE，与请求密封
       同一个开关；见 post_win）：hub 收到即另存 key 文件并**自动扫币**——私钥一解出
       全网谁都能扫走奖金，「命中 → 广播」的窗口期直接决定钱是否到手
     - exit 1（未找到）: 实际推进 = 本轮 status.log 累计 keys 差值（精确值，优先）
          解析不到 status.log 时回退: "Total 2^X"（有效 key 数）÷ KEYS_PER_EFFECTIVE（= 1）
          current_hex = start + 实际推进（= 下一个待扫 key）
          若 current >= end_hex → POST done（chunk 扫完）
          否则 → POST release {current_hex}（断点交还、chunk 回 pending）
                → 回到步骤 2 重新 claim 新区间
     - 其他退出码（崩溃）: 同上按 status.log / Total 上报 → 回到步骤 2
       连续 3 轮零推进（两种来源都拿不到）→ 报错退出，防死循环
  5. 任何 heartbeat/done/release 收到 404/409 → lease 已丢 → 放弃本 chunk 直接重新 claim
  6. solved=true（status.meta.solved / claim 响应 / 心跳响应）→ puzzle 已被其他
     worker 命中 → 立即终止 VanitySearch.exe（断点已无意义）→ 整个 run 退出
  7. Ctrl+C: 先向 exe 转发 CTRL_BREAK_EVENT（定制版 exe 的 CtrlHandler 会等当前
     批次结束、join 线程、写精确 status.log 后以 code 1 退出），Python 随后读
     status.log 拿精确推进 → POST release（精确断点）→ 退出。
     等待优雅退出上限 GRACEFUL_EXIT_TIMEOUT，超时才强杀；第二次 Ctrl+C 立即强杀退出

用法:
  python vanity_worker.py
依赖：纯标准库即可明文匿名运行（Python 3.8+）；**auth 轨需额外**
  pip install coincurve cryptography   # worker 机上；缺 → 见到 identity.json 会明确报错退出
  本脚本同目录放一份 envelope.py（hub backend/app/envelope.py 的**逐字节副本**）
  ——部署时两个文件一起拷到 luckfind 可执行文件所在目录；缺 → 同样在见到
  identity.json 时明确报错退出，匿名明文轨不受影响（见「加解密原语」节）

实际推进的 keys 数（精度优先级）:
  1. status.log（exe 同目录，每轮结束覆盖写一行: <unix时间戳> <本轮累计keys> <起始私钥hex>）
     → exe 每轮为全新进程，counters 从头累计 → 本轮值 = 本轮实际推进，直接用（精确）。
       注意：不能与上轮做差值——扫描是确定性的（同 start/同网格/同时长 → 每轮累计值
       几乎相同），差值会≈0 被误判零推进。
  2. 进度行 "Total N keys"（新格式直接给 keys 数；旧格式 2^X 按真实 key 解释）
     → 仅运行中心跳（status.log 每轮结束才写）与 status.log 解析失败时兜底
  -n 是"整机实际 key 预算"（counted ≥ 2^n 时 exe 自行退出；计数器与真实 key 1:1），
  一轮的实际推进 ≈ 2^n；status.log 写的就是实际推进（真实 key，1:1）。
  高报进度 → hub 断点前跳 → 中间的 key 永不被扫 → 永远扫不到目标（宁可少报）。
"""

import json
import os
import re
import signal
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime, timezone

# 可选加密依赖（auth 轨 / v2 信封用）：明文匿名轨不依赖它们。identity.json 存在但缺 → 启动报错
# exit(1)（见 load_identity），绝不静默降级明文。
try:
    from coincurve import PublicKey  # noqa: E402
    from cryptography.exceptions import InvalidTag  # noqa: E402
    from cryptography.hazmat.primitives.ciphers.aead import AESGCM  # noqa: E402
except ImportError:
    PublicKey = InvalidTag = AESGCM = None

# ── 身份与加解密原语：一律用 hub 的两份**逐字节副本**，本文件不重写 ──
# v1/v2 信封要求三方逐字节一致：hub `backend/app/{envelope,nostr}.py`、luckfind Rust
# `src/clientauth.rs`、本脚本。原先是把 envelope.py 手工镜像成 _hex_bytes/_even_lift/
# _shared_x/_pair_key/_decrypt_auth_v1/_encrypt_v2/_decrypt_v2——一份必须与上游对齐、
# 却各自独立演化的副本，v2 一升级就会漂。现在改为 vendor：
#   身份派生/归一化 → nostr.pubkey_from_secret / nostr.normalize_pubkey / nostr.npub_sha256
#   v1 解信封、pair-key、请求密封、响应解封
#                   → envelope.decrypt_for / static_key / encrypt_static / decrypt_static
# 两个模块都自包含（只用 stdlib + coincurve + cryptography，无包内依赖），部署时与本脚本
# 一起拷到 luckfind 可执行文件所在目录即可。升级 hub 时用新版本覆盖，`diff` 应为空
# （hub 身份钉扎的摘要口径就来自 nostr.npub_sha256，见 HUB_NPUB_SHA256）。
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from envelope import decrypt_for, decrypt_static, encrypt_static, static_key  # noqa: E402
except ImportError:  # 缺文件 → 匿名轨照跑；auth 轨在 load_identity 里明确报错退出
    decrypt_for = decrypt_static = encrypt_static = static_key = None
try:
    from nostr import normalize_pubkey, npub as to_npub, npub_sha256, pubkey_from_secret  # noqa: E402
except ImportError:
    normalize_pubkey = to_npub = npub_sha256 = pubkey_from_secret = None

# decrypt_for（v1）**不**把 InvalidTag 收成 ValueError（与 decrypt_static 不对称，见
# envelope.py 里那句 `# tag 不匹配抛 InvalidTag`），所以 v1 调用侧必须显式接住它。
# cryptography 缺席时 InvalidTag 是 None，不能直接塞进 except 元组。
AUTH_DECRYPT_ERRORS = (ValueError, KeyError, TypeError, UnicodeDecodeError) + \
    ((InvalidTag,) if InvalidTag is not None else ())

# ─────────────────────────────────────────────────────────────
# 配置常量
# ─────────────────────────────────────────────────────────────

HUB_URL = "http://192.168.18.69:42069"        # 远程 hub 端点
# 注意：HUB_URL 是**寻址**，不是信任根——地址可以照写而对面是别人（ARP/DNS/路由劫持都能
# 做到），"URL 对上"证明不了任何事。真正证明"对面是那台 hub"的只有它的公钥，见下面的
# HUB_NPUB_SHA256。

# hub 身份钉扎（auth 轨的**信任根**）：auth 响应里本来就有 hub 的公钥，把它转成 npub 地址
# 再取 sha256，必须与这里相同，否则 exit(1)。**不是 TOFU**——不做"首次自动信任"、不落任何
# 状态文件：TOFU 每次重启都是一次可被冒充的"首次接触"，而 win 现在会带私钥上行
# （post_win），那条信道必须是钉死的。钉扎无窗口、无状态，跟重启几次无关。
#
# 这里就写 **npub 地址的 sha256**（64 位小写 hex）——一个常量，不读环境变量、不读任何
# 文件；要换 hub 身份就直接改这一行（那本来就该是人工动作）。取值 = hub 机
# backend/data/identity.json 的 `npub_sha256` 字段（scripts/nostr.py create 生成、
# `-f <文件> verify` 会校验它与 npub 自洽）。
#
# 为什么钉摘要而不是 npub 本身：npub 就是公钥的 bech32 编码，能直接还原出公钥——摘要
# 反推不出（sha256 原像），所以本文件被看到也不等于泄露 hub 身份。钉扎强度两者相同。
#
# 下面这串取自 hub 机的 backend/data/identity.json（2026-09-13 核对）。hub 身份没换过就
# 一直有效；对不上会 exit(1)，不会静默放行。
HUB_NPUB_SHA256 = "709036f6387523b2203bc46047a2f13383e5ec48e86a64ddbada2a776cc00c55"

GPU_ROTATE = 39                               # -n 参数：每轮整机实际 key 预算 = 2^33 = 8,589,934,592（实测一轮 ≈ 8.63e9）
# claim 上报的 capability = 2^GPU_ROTATE = 8,589,934,592：本轮 GPU 碰撞 key 预算，
# hub 据此拆分 chunk 宽度。取预算值略低于实测推进（status.log 为准）——宁少报不跳号；
# 本地扫描照常满预算，上报值绝不反向压缩本地计算。
CAPABILITY = 2 ** GPU_ROTATE
TARGET_ADDRESS = "1PWo3JeB9jrGwfHDNpdGK54CRas7fsVzXU"

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
VANITY_EXE = os.environ.get(
    "VANITY_EXE",
    os.path.join(BASE_DIR, "VanitySearch.exe"),  # 默认与本脚本同目录
)

USE_GPU = True                                 # False → 纯 CPU 模式（不加 -gpu）
GPU_ID = 0                                     # -gpuId
CLAIM_COUNT = 1                                # 每线程同时持有 ≤1 个 chunk

HEARTBEAT_INTERVAL = 30.0                      # 秒；30s ≪ hub 回收线 120s
CLAIM_IDLE = 2.0                               # 无 chunk 可领时的重试间隔
REQUEST_TIMEOUT = 15.0                         # 单请求超时（与 remote.rs 一致）
STARTUP_RETRY = 90.0                           # 启动连接重试上限
LOG_THROTTLE = 30.0                            # hub 故障时日志节流
HANG_TIMEOUT = 600.0                           # 进程 10 分钟无输出 → 视为卡死杀掉
GRACEFUL_EXIT_TIMEOUT = 60.0                   # Ctrl+C 后等 exe 优雅退出的上限（超时强杀）

# ── 实际推进换算（兜底系数） ──────────────────────────────
# 优先来源是 exe 同目录的 status.log（每轮结束写入: <unix时间戳> <累计keys> <起始私钥hex>）。
# 每轮是全新进程、counters 从头累计 → 本轮值就是本轮实际推进，直接用（不除系数，也不与
# 上轮做差值——同 start/同网格/同时长时每轮累计值几乎相同，差值会≈0 被误判零推进）。
# 只有运行中心跳（文件每轮结束才写）或 status.log 解析失败时，才用进度行换算：
#
#   实际推进 ≈ 进度行 keys / KEYS_PER_EFFECTIVE   （向下取整，宁少报不跳号）
#
# 系数 = 1：exe 现在每个私钥只检 1 个点、计数器 1:1（上游会额外检 5 个 GLV/取反
# 变体并把它们也计入，那时系数是 6——这 5 个点永远落在 chunk 之外，已移除）。
# 因此进度行/status.log 的 keys 就是真实推进，不再需要任何换算。
# 注意：跑旧版 exe（计数器含 6 倍膨胀）时必须把这里改回 6.0，否则会少报 6 倍。
KEYS_PER_EFFECTIVE = 1.0

# 昵称（旧自由文本 worker_id）：只作 /api/auth 的 name 上报（供 hub UI 显示）+ 本地
# 日志标识。**干活端点（claim/heartbeat/done/win/release）的 worker_id 一律用本机身份
# pubkey**（auth 轨，见 auth_register / WIRE_ID）——hub 只有见到「worker_id = 已登记
# pubkey」才把活跃/keys 回流进该 client 行（worker_id 双语义，hub docs/remote-api.md §1）。
WORKER_ID = "vanity-py-" + re.sub(
    r"[^a-z0-9-]", "", socket.gethostname().lower()
)[:40]

# 本地 Nostr 身份（identity.json，与 luckfind 同 schema：pubkey/secret_key 64-hex 等）。
# 默认读本脚本所在目录——vanity_worker.py 通常与 luckfind 同目录，直接共用其 identity.json
# （也可以 LANHUB_IDENTITY_FILE 覆盖）。**存在 → 期望 auth**：需加密依赖，secret 只进内存
# （load_identity 自检 pubkey↔secret_key 派生一致）；**缺失 → 明文匿名昵称运行**（用户
# 2026-09 拍板：opt-in by omission），WIRE_ID = WORKER_ID，业务不加密，旧行为。
IDENTITY_FILE = os.environ.get(
    "LANHUB_IDENTITY_FILE", os.path.join(BASE_DIR, "identity.json")
)

# auth 轨状态（load_identity / auth_register 设置）：
AUTH_MODE = False    # True = 已登记身份，业务请求/响应走 v2 静态信道
ID_PUBKEY = None     # 己方 pubkey（64-hex 小写）
ID_SECRET = None     # 己方 secret_key（64-hex 小写）——**只留内存**，绝不落盘/打印/上传
HUB_PUBKEY = None    # hub 的 Nostr 公钥（解开 auth v1 信封拿到，**当场比对
                     # HUB_NPUB_SHA256 摘要**，见 auth_register；此后供业务 v2 密封用）

# 干活端点 worker_id：auth 轨 = 本机身份 pubkey（auth_register 设置）；明文匿名昵称轨 =
# WORKER_ID（load_identity 后 main 设置）。
WIRE_ID = None

FOUND_DIR = os.path.join(BASE_DIR, "found")
LOG_DIR = os.path.join(BASE_DIR, "logs")

# exe 每轮结束写入所在目录的 status.log: <unix时间戳> <累计keys> <起始私钥hex>
STATUS_LOG = os.path.join(os.path.dirname(os.path.abspath(VANITY_EXE)), "status.log")

# ─────────────────────────────────────────────────────────────
# 小工具
# ─────────────────────────────────────────────────────────────

def log(msg):
    print("[%s] %s" % (datetime.now(timezone.utc).strftime("%H:%M:%S"), msg),
          flush=True)


class HubError(Exception):
    """hub 不可达（传输层错误，与 lease 无关）。"""


class SolvedError(Exception):
    """puzzle 已被其他 worker 命中（solved=true），应立即停止扫描。"""


class FatalError(Exception):
    """不可继续的错误（hub 身份不是当初 auth 的那台 / 响应信封解不开）——必须整个
    run 退出，绝不带着坏状态继续扫。

    **为什么不直接 sys.exit**：这个异常可能在 watchdog 子线程里抛出（心跳走
    `http_json` → `_decrypt_resp_body`）。非主线程里的 SystemExit 只结束该线程、
    进程照常跑——心跳静默消失，hub 120s 后按最后心跳回收 lease（chunk 可能被别的
    worker 领走），Ctrl+C 的优雅退出/精确断点上报与卡死保护也一并失效，本机却继续
    空烧 GPU 到本轮结束。所以统一抛这个异常：主线程直接退，子线程交回主线程退。"""


# ── 加解密原语一律来自 vendored envelope.py（见文件头 import 节），本文件不再实现 ──
# 对应关系：v1 解信封 = envelope.decrypt_for；pair-key = envelope.static_key；
# 请求密封 = envelope.encrypt_static；响应解封 = envelope.decrypt_static。


def _json_or_none(raw):
    try:
        return json.loads(raw)
    except (ValueError, UnicodeDecodeError):
        return None


def _decrypt_resp_body(obj):
    """AUTH_MODE 下 hub 会把受保护 POST 的成功/错误体加密成 `{"enc": v2}` → 解回明文
    JSON；明文旧 hub / 匿名轨 / WireError 明文 detail → 原样。信封在但解不开 = 对端不是
    当初 auth 的那台 hub（钉扎违背）→ 抛 FatalError（**不是 sys.exit**——本函数也会在
    watchdog 子线程里被调到，见 FatalError 的 docstring），绝不拿明文当进度/命中状态继续跑。"""
    if not AUTH_MODE or HUB_PUBKEY is None or not isinstance(obj, dict):
        return obj
    enc = obj.get("enc")
    if not isinstance(enc, dict):
        return obj
    try:
        plain = decrypt_static(ID_SECRET, HUB_PUBKEY, enc, aad_pub_hex=HUB_PUBKEY)
    except AUTH_DECRYPT_ERRORS as e:
        raise FatalError(
            "hub 业务响应信封解密失败：%s（hub 身份不是当初 auth 的那台？）" % e) from e
    try:
        return json.loads(plain.decode("utf-8"))
    except (ValueError, UnicodeDecodeError) as e:
        raise FatalError("hub 响应解密后不是合法 JSON：%s" % e) from e


def http_json(method, path, body=None):
    """发 HTTP 请求，返回 (status, json_body)。网络/超时错误抛 HubError。

    AUTH_MODE + POST + 非 /api/auth → 把原 body 包成 `{"pubkey": 己方, "enc": v2 信封}`
    再发送（hub transport 进路由前自动解密）；返回侧对 hub 加密的响应体统一解封
    （_decrypt_resp_body）。GET /api/status 与 /api/auth 登记请求保持明文。"""
    url = HUB_URL + path
    send = body
    if AUTH_MODE and method == "POST" and path != "/api/auth":
        if body is None:
            body = {}
        # secret/pubkey 恒在（AUTH_MODE 只在 load_identity 校验通过后置 True）
        # aad = 发送方 = 本机 pubkey（hub wire.unwrap 用 client_pub 作 aad 解）
        send = {"pubkey": ID_PUBKEY,
                "enc": encrypt_static(ID_SECRET, HUB_PUBKEY,
                                      json.dumps(body).encode("utf-8"),
                                      aad_pub_hex=ID_PUBKEY)}
    data = json.dumps(send).encode("utf-8") if send is not None else None
    req = urllib.request.Request(url, data=data, method=method)
    req.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(req, timeout=REQUEST_TIMEOUT) as resp:
            return resp.status, _decrypt_resp_body(_json_or_none(resp.read()))
    except urllib.error.HTTPError as e:
        return e.code, _decrypt_resp_body(_json_or_none(e.read()))
    except (urllib.error.URLError, OSError, TimeoutError) as e:
        raise HubError(str(e))


def is_lease_lost(status):
    """404/409 = 该 chunk 的 lease 已不归我们（remote.rs:113-115）。"""
    return status in (404, 409)


class Chunk:
    __slots__ = ("id", "start_hex", "current_hex", "end_hex",
                 "start_int", "current_int", "end_int")

    def __init__(self, c):
        self.id = c["id"]
        self.start_hex = c["current_hex"]
        self.current_hex = c["current_hex"]
        self.end_hex = c["end_hex"]
        self.start_int = int(c["current_hex"], 16)
        self.current_int = self.start_int
        self.end_int = int(c["end_hex"], 16)

    def advance(self, actual_keys):
        """
        按"实际推进的 key 数"推进断点，返回 (current_int, 是否扫完)。
        current = start + actual_keys = 下一个待扫 key（协议语义）。
        少推进无害（重复扫），多推进会跳号，调用方应传向下取整的值。
        """
        cur = self.start_int + int(actual_keys)
        return cur, cur >= self.end_int


# ─────────────────────────────────────────────────────────────
# auth 轨（client-auth：登记 + 解信封拿 hub 公钥 + 业务 v2 信封；见 AUTH_MODE）
# ─────────────────────────────────────────────────────────────

def load_identity():
    """加载本机身份 → 设 AUTH_MODE/ID_PUBKEY/ID_SECRET（全内存）。

    - identity.json **存在** → 期望 auth：需 coincurve/cryptography + 同目录的 vendored
      envelope.py / nostr.py（缺任一 → exit(1)，绝不静默降级明文）；读 pubkey + secret_key
      并用 secret_key 派生公钥自检一致（防篡改/不自洽身份，判据同 hub nostr.pubkey_from_secret
      / luckfind clientauth.rs::load_identity）→ AUTH_MODE=True。与 luckfind 同 schema；
      默认路径 = 本脚本所在目录（通常与 luckfind 同目录，共用其 identity.json），可
      LANHUB_IDENTITY_FILE 覆盖。
    - identity.json **缺失** → 明文匿名昵称运行：AUTH_MODE 保持 False，不 exit（用户
      2026-09 拍板：opt-in by omission）。"""
    global AUTH_MODE, ID_PUBKEY, ID_SECRET
    if not os.path.isfile(IDENTITY_FILE):
        log("未发现 %s — 明文匿名昵称运行（worker_id = %s）" % (IDENTITY_FILE, WORKER_ID))
        return
    # 身份在 = 期望 auth：缺加密库 / 缺 vendored envelope.py、nostr.py 都不是降级理由，明确报错
    # （npub_sha256 也要检出：钉扎摘要由它算，缺了就没法验 hub 身份——老的 nostr.py 副本
    #   正好缺这个函数，会在这里被明确拦下，而不是等到 auth 时莫名其妙地全都不匹配）
    if (PublicKey is None or AESGCM is None
            or static_key is None or pubkey_from_secret is None or npub_sha256 is None):
        log("找到 %s，但缺加密依赖（coincurve / cryptography / 同目录 envelope.py + nostr.py）"
            "— 无法开启 auth。" % IDENTITY_FILE)
        log("请 pip install coincurve cryptography，并把 hub 的 backend/app/envelope.py 与 "
            "nostr.py 逐字节拷到本脚本同目录（或删除身份文件退回明文匿名）")
        sys.exit(1)
    try:
        with open(IDENTITY_FILE, "r", encoding="utf-8") as f:
            doc = json.load(f)
    except (ValueError, OSError) as e:
        log("身份文件 %s 不是合法 JSON：%s" % (IDENTITY_FILE, e))
        sys.exit(1)
    if not isinstance(doc, dict):
        log("身份文件 %s 顶层应为 JSON 对象" % IDENTITY_FILE)
        sys.exit(1)
    sk = doc.get("secret_key")
    if not isinstance(sk, str):
        log("身份文件 %s 缺 secret_key（64-hex）" % IDENTITY_FILE)
        sys.exit(1)
    # 归一化 + 自检都交给 hub 的 nostr.py：pubkey 接受 64-hex / npub1…（与 hub
    # normalize_pubkey 同口径）；secret_key 非 64-hex / 非法标量 → ValueError
    try:
        pk = normalize_pubkey(doc.get("pubkey"))
        derived = pubkey_from_secret(sk)
    except (ValueError, TypeError) as e:
        log("身份文件 %s 非法：%s" % (IDENTITY_FILE, e))
        sys.exit(1)
    if derived != pk:
        log("身份文件 %s 不自洽：pubkey ≠ 由 secret_key 派生的公钥。请重新生成。" % IDENTITY_FILE)
        sys.exit(1)
    AUTH_MODE, ID_PUBKEY, ID_SECRET = True, pk, sk.lower()
    log("身份: pubkey=%s…（auth 轨；secret 只留内存，绝不落盘/上传）" % (ID_PUBKEY[:16]))


def check_hub_pinned(hub_pubkey):
    """auth 拿到的 hub 公钥必须与 HUB_NPUB_SHA256 相符，否则 exit(1)。

    比对的是 **npub 地址的 sha256 摘要**：auth 响应里的公钥 → npub（bech32）→ sha256 →
    与脚本里钉死的摘要比。摘要口径 = hub 的 `nostr.npub_sha256`（也就是 hub 机
    identity.json 的 `npub_sha256` 字段），实现来自 vendored nostr.py，与 hub 逐字节同源
    ——不自己另算一套，免得口径漂移导致"全都对不上"。

    为什么必须有这一关：v1 auth 信封是 ECIES（发送方一次性密钥），**只证明收件人能解开，
    不证明发送方持钥**。所以任何能劫持 LAN 的中间人都可以在 auth 响应里塞一把自己的 hub
    公钥，本脚本解得开、也就"学到"了它——此后所有业务流量（含 win 带上的私钥）都加密给
    攻击者。公钥就是从 auth 响应里直接拿的，要做的就是把它钉死。

    与 TOFU（首次自动信任 + 落状态文件，luckfind 2026-09-13 之前 `clientauth.rs::
    remember_hub` 的做法，现已删除）的区别：钉扎**没有可被冒充的"首次接触"**，也不落任何
    文件——每次启动都是拿钉死的常量比对，重启多少次都一样，不存在"某一次启动被替换、然后
    被持久化"的窗口。代价是换 hub 身份要改脚本里那行常量（那本来就该是人工动作）。

    两个客户端现在模型一致，只是钉扎值的来源不同：本脚本是**文件里的常量**
    （HUB_NPUB_SHA256，单机单 hub），luckfind 是**配置项** `[remote] npub_sha256`
    （一个二进制要连多个 hub）。校验口径完全相同（都走 vendored `nostr.npub_sha256`）。
    失败码不同是各自程序的既有约定：本脚本 exit(1)，luckfind exit(2)。"""
    pinned = HUB_NPUB_SHA256.strip().lower()
    if not re.fullmatch(r"[0-9a-f]{64}", pinned):
        # 常量被改坏（含被清空）→ exit(1)：**绝不因为"配置读不出来"就放行**。顺手把本次
        # 实收的摘要打出来，操作者可以直接拿它填回常量（当然要先核对来源）。
        log("!! HUB_NPUB_SHA256 不是 64 位小写 hex：%r" % HUB_NPUB_SHA256)
        log("   本次 auth 拿到的 hub 公钥：%s" % hub_pubkey)
        log("   其 npub 地址：%s" % to_npub(hub_pubkey))
        log("   其 npub_sha256：%s" % npub_sha256(hub_pubkey))
        sys.exit(1)
    got = npub_sha256(hub_pubkey)
    if got != pinned:
        log("!! hub 身份与钉扎摘要不符——拒绝连接。")
        log("   钉扎摘要：%s" % pinned)
        log("   实收摘要：%s" % got)
        log("   本次 auth 拿到的 hub 公钥：%s（npub %s）"
            % (hub_pubkey, to_npub(hub_pubkey)))
        log("   hub 的 Nostr 公钥不应改变。若中间有人（LAN 劫持），这正是该拦下的情形；"
            "若 hub 确实换了身份，请核对后用 hub 机 identity.json 的 npub_sha256 更新"
            " HUB_NPUB_SHA256。")
        sys.exit(1)


def auth_register():
    """登记 + 把干活 worker_id 切到 pubkey + 校验 hub 公钥钉扎。

    POST /api/auth {pubkey, name=昵称} → hub UPSERT clients 行 → **解开响应里的 v1 ECIES
    信封**（`envelope.decrypt_for`）拿 `{hub_pubkey, server_time}` → 比对
    HUB_NPUB_SHA256（`check_hub_pinned`，不符 → exit(1)）→ 内存 HUB_PUBKEY 供业务
    v2 密封用。解得开信封 = 声明的 pubkey 与本地私钥匹配（验证通过）；hub 拒绝（403/422，
    带 detail）、信封解不开、hub 公钥非法或与钉扎值不符 → 打印原因 exit(1)；传输层错误 2s
    重试，上限 STARTUP_RETRY。"""
    global WIRE_ID, HUB_PUBKEY
    pk = ID_PUBKEY
    t0 = time.time()
    while True:
        try:
            status, body = http_json("POST", "/api/auth", {
                "pubkey": pk,
                "name": WORKER_ID,
            })
        except HubError as e:
            if time.time() - t0 > STARTUP_RETRY:
                log("auth 登记：hub 不可达超时（%.0fs）：%s" % (STARTUP_RETRY, e))
                sys.exit(1)
            log("auth 登记失败（hub 不可达？）：%s，2s 后重试" % e)
            time.sleep(2.0)
            continue
        if status != 200:
            detail = body.get("detail") if isinstance(body, dict) else None
            log("auth 登记被拒（HTTP %s）：%s" % (status, detail))
            sys.exit(1)
        break
    auth_env = (body or {}).get("auth")
    if not isinstance(auth_env, dict):
        log("auth 响应缺少 auth 信封（hub 太旧？）")
        sys.exit(1)
    try:
        # envelope.decrypt_for 的 tag 失败抛 InvalidTag（不是 ValueError）——见 AUTH_DECRYPT_ERRORS
        inner = json.loads(decrypt_for(ID_SECRET, ID_PUBKEY, auth_env).decode("utf-8"))
        hub_pub = inner.get("hub_pubkey")
    except AUTH_DECRYPT_ERRORS as e:
        log("auth 信封解密失败：%s（pubkey 声明与本地私钥不符 / 被篡改？）" % e)
        sys.exit(1)
    if not isinstance(hub_pub, str) or not re.fullmatch(r"[0-9a-fA-F]{64}", hub_pub):
        log("auth 载荷缺合法 hub_pubkey")
        sys.exit(1)
    # 钉扎比对**先于**建信道：先验明对面是不是那台 hub，再谈加密给它。归一化后再比——
    # 大小写差异不该算不符，但字节不同必须拦下。
    check_hub_pinned(hub_pub.lower())
    # hub 公钥必须是合法曲线点（业务 v2 密封要对它做 ECDH 派生 pair-key）——派生一次作
    # 证明；非法（被篡改/坏 hub）→ exit(1)，不带着坏 key 开始加密扫描（镜像 remote.rs）。
    try:
        static_key(ID_SECRET, hub_pub)
    except ValueError as e:
        log("hub 公钥非法，无法建立业务加密信道：%s" % e)
        sys.exit(1)
    WIRE_ID = pk
    HUB_PUBKEY = hub_pub.lower()
    # 日志只打钉扎摘要前缀，不打 hub 公钥/npub——那是钉扎摘要存在的意义（见 check_hub_pinned）
    log("auth ok · hub_sha256=%s… name=%s（已比对钉扎摘要）"
        % (HUB_NPUB_SHA256[:16], WORKER_ID))
    return pk


# ─────────────────────────────────────────────────────────────
# hub 交互
# ─────────────────────────────────────────────────────────────

def claim_chunk():
    """领取 1 个 chunk。无 pending → 返回 None；puzzle 已 solved → 抛 SolvedError。"""
    status, body = http_json("POST", "/api/chunks/claim", {
        "worker_id": WIRE_ID,
        "count": CLAIM_COUNT,
        "capability": CAPABILITY,   # 每轮碰撞 key 预算，hub 据此控制给本 worker 的 chunk 宽度
    })
    if status != 200 or body is None:
        raise HubError("claim status=%s" % status)
    if body.get("solved"):
        raise SolvedError()
    if not body.get("granted") or not body.get("chunks"):
        return None
    return Chunk(body["chunks"][0])


def post_heartbeat(chunk, current_hex, keys=None, rate=None):
    """返回 (status, solved)。solved=true → puzzle 已被其他 worker 命中。"""
    status, body = http_json("POST", "/api/chunks/%d/heartbeat" % chunk.id, {
        "worker_id": WIRE_ID,
        "current_hex": current_hex,
        "keys": keys,
        "rate": rate,
    })
    return status, (body or {}).get("solved", False)


def post_done(chunk):
    status, _ = http_json("POST", "/api/chunks/%d/done" % chunk.id,
                          {"worker_id": WIRE_ID})
    return status


def post_win(chunk, private_key):
    """命中上报（取代 done）：hub 落 win 记录 + 置 puzzle solved。返回 (status, body)。

    200 = 本 worker 先命中，puzzle 标记 solved；409 = 已被其他 worker 先标记——无妨，
    私钥已本地保存，且**失败的调用带私钥照样**会让 hub 落 key 文件并补触发扫币
    （赢家可能在匿名轨、不带私钥，输家这把才是全场唯一一份）。

    **private_key 只在 auth 轨上行**（判据 AUTH_MODE = 与 http_json 密封请求同一个开关，
    对齐 `remote.rs::win_body`）：此时 body 已被 v2 信封密封，私钥不走明文；hub 收到非空
    private_key 会另存 `key.txt`（0600）并**自动扫币**。匿名明文轨是明文 HTTP，**一律不发**
    （hub 记 no-key），私钥只留本地、事后由运维 `python3 -m app.sweep --key` 补扫。

    private_key 是**必填参数**而非可选：只有命中才调本函数，而命中必有私钥。做成可选就等于
    给"忘了传"留一条编译得过、hub 却永远收到 no-key 的静默通道——而"命中 → 广播"的窗口期
    直接决定那笔奖金是否到手。
    """
    req = {"worker_id": WIRE_ID, "chunk_id": chunk.id}
    if AUTH_MODE:
        req["private_key"] = private_key
    status, body = http_json("POST", "/api/win", req)
    return status, body or {}


def post_release(chunk, current_hex):
    status, _ = http_json("POST", "/api/chunks/%d/release" % chunk.id, {
        "worker_id": WIRE_ID,
        "current_hex": current_hex,
    })
    return status


def get_status():
    _, body = http_json("GET", "/api/status")
    return body or {}


def status_counts(st):
    """从 /api/status 取 (pending, running) — 计数在 summary 里，不在顶层。"""
    s = st.get("summary") or {}
    return s.get("pending", 0), s.get("running", 0)


# ─────────────────────────────────────────────────────────────
# VanitySearch 运行
# ─────────────────────────────────────────────────────────────

def build_cmd(chunk):
    cmd = [VANITY_EXE]
    if USE_GPU:
        # -t 0 = 跳过 CPU 线程，只 GPU 碰撞（避免 CPU 线程在 2^64 偏移处空耗预算）
        # , "-g", "8192,256" #8192无法正常运行
        cmd += ["-gpu", "-gpuId", str(GPU_ID), "-t", "0" , "-g", "4096,256"]
    cmd += ["-start", chunk.current_hex, "-n", str(GPU_ROTATE), TARGET_ADDRESS]
    return cmd


# 进度行（新/旧两种格式并存）：
#   旧: [108.73 Mkey/s][Total 2^41.42][Prob 0.0%][50% in 17.3s]
#   新: [2166.59 Mkey/s][Total 43989860352 keys (+4341104640 this round)]...
RE_TOTAL = re.compile(r"Total\s+(?:2\^([0-9.]+)|([0-9]+)\s+keys)")
RE_MKEY = re.compile(r"([0-9.]+)\s*Mkey/s")
RE_KEY64 = re.compile(r"\b[0-9a-fA-F]{64}\b")


def parse_total(buf):
    """从进度输出取累计有效 keys（两种格式统一为数值）。"""
    m = RE_TOTAL.search(buf)
    if not m:
        return None
    if m.group(1):        # 旧格式 2^X → 有效 keys = 2^X
        return 2.0 ** float(m.group(1))
    return float(m.group(2))   # 新格式直接给 keys 数


def read_status():
    """读 status.log 最后一行 → (unix_ts, 累计keys, 起始私钥hex64) 或 None。
    exe 写入的起始私钥 hex 是紧凑格式（如 "1"），这里零填充到 64 位。"""
    try:
        with open(STATUS_LOG, "rb") as f:
            raw = f.read().decode("utf-8", "replace").strip()
        if not raw:
            return None
        line = raw.splitlines()[-1].strip()
        parts = line.split()
        if len(parts) < 3:
            return None
        ts, total = int(parts[0]), int(parts[1])
        start_hex = parts[2].lower()
        if not re.fullmatch(r"[0-9a-f]{1,64}", start_hex):
            return None
        return ts, total, start_hex.zfill(64)
    except (OSError, ValueError, IndexError):
        return None


def wait_status_new(base_ts, timeout=5.0):
    """轮询 status.log 直到出现时间戳 > base_ts 的新行（exe 退出后文件写入有延迟）。"""
    deadline = time.time() + timeout
    while time.time() < deadline:
        s = read_status()
        if s and s[0] > base_ts:
            return s
        time.sleep(0.2)
    return None


TOTAL_KEYS = [0]   # 整机累计有效 keys（跨 run 累计，供心跳 keys 字段）


def run_vanity(chunk, stop_event):
    """
    运行一轮 VanitySearch；心跳 watchdog 线程每 30s 上报进度。
    返回 dict: {exit_code, found_key, effective_keys, hang, lease_lost, solved, fatal, output}
    `fatal` 非 None = 心跳线程撞上 FatalError（hub 身份被替换等），调用方须立即退出。
    """
    os.makedirs(LOG_DIR, exist_ok=True)
    # 独立进程组：控制台 Ctrl+C 不再直达 exe，转发时机完全由 Python 掌控。
    # （Windows 上 CTRL_C_EVENT 无法定向发给单个子进程，CTRL_BREAK_EVENT 可以发给
    # 进程组；定制版 exe 的 CtrlHandler 对 CTRL_C/CTRL_BREAK 一视同仁。）
    flags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
    proc = subprocess.Popen(
        build_cmd(chunk),
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        creationflags=flags,
    )
    PROC[0] = proc

    stats = {"effective": 0.0, "rate": 0.0, "last_output": time.time(),
             "lease_lost": False, "hang": False, "solved": False, "fatal": None}

    def actual_advance():
        """本轮实际推进的 key 数（有效数 ÷ 系数，向下取整：宁少报不跳号）。"""
        eff = stats["effective"]
        return int(eff / KEYS_PER_EFFECTIVE) if eff else 0

    def current_hex():
        return "%064x" % (chunk.start_int + actual_advance())

    def watchdog():
        last_beat = time.time()
        while proc.poll() is None:
            now = time.time()
            if stop_event.is_set():
                # Ctrl+C：先转发事件让 exe 自己优雅退出（等当前批次结束、join 线程、
                # 写精确 status.log 后以 code 1 退出），轮询等它退出，超时才强杀。
                # release 不在 watchdog 里发：等 exe 退出后由主循环读 status.log
                # 拿精确推进再上报（见 main 的 Ctrl+C 分支）。
                try:
                    if os.name == "nt":
                        proc.send_signal(signal.CTRL_BREAK_EVENT)
                    else:
                        proc.send_signal(signal.SIGINT)
                except OSError:
                    proc.kill()
                deadline = time.time() + GRACEFUL_EXIT_TIMEOUT
                while proc.poll() is None and time.time() < deadline:
                    time.sleep(0.2)
                if proc.poll() is None:
                    log("!! exe 未在 %.0fs 内优雅退出，强制终止" % GRACEFUL_EXIT_TIMEOUT)
                    proc.kill()
                break
            # 30s 心跳（进程存活时保持 lease 与进度）
            if now - last_beat >= HEARTBEAT_INTERVAL:
                last_beat = now
                try:
                    st, solved = post_heartbeat(
                        chunk, current_hex(),
                        TOTAL_KEYS[0] + int(stats["effective"]) if stats["effective"] else None,
                        int(stats["rate"] * 1e6) if stats["rate"] else None)
                    if solved:
                        # puzzle 已被其他 worker 命中：立即终止碰撞，断点已无意义
                        log("puzzle 已被其他 worker 命中（心跳 solved=true），终止 VanitySearch")
                        stats["solved"] = True
                        proc.kill()
                        break
                    if is_lease_lost(st):
                        stats["lease_lost"] = True
                        proc.kill()
                        break
                except FatalError as e:
                    # hub 身份被替换 / 响应信封解不开：**不能在这里 sys.exit**——本线程
                    # 里的 SystemExit 只结束自己，进程照跑，心跳静默消失（lease 120s 后
                    # 被回收、Ctrl+C 优雅退出与卡死保护一并失效）。记下来交回主线程退。
                    log("!! %s" % e)
                    stats["fatal"] = e
                    proc.kill()
                    break
                except HubError:
                    pass  # hub 不可达：重排节流，不丢 lease，恢复后继续心跳
            # 卡死保护
            if now - stats["last_output"] > HANG_TIMEOUT:
                log("!! chunk %d 卡死（%.0fs 无输出），强制终止" % (chunk.id, HANG_TIMEOUT))
                stats["hang"] = True
                proc.kill()
                break
            time.sleep(1)

    t = threading.Thread(target=watchdog, daemon=True)
    t.start()

    # 读输出（进度行用 \r 刷新，按字节读）
    buf = ""
    found_key = None
    try:
        while True:
            read = proc.stdout.read1(65536) if hasattr(proc.stdout, "read1") \
                else proc.stdout.read(65536)
            if not read:
                break
            buf += read.decode("utf-8", "replace")
            stats["last_output"] = time.time()
            total = parse_total(buf)
            if total:
                stats["effective"] = total
            m = RE_MKEY.search(buf)
            if m:
                stats["rate"] = float(m.group(1))
            if found_key is None:
                mk = RE_KEY64.search(buf)
                if mk:
                    found_key = mk.group(0).lower()
    finally:
        try:
            proc.wait(timeout=GRACEFUL_EXIT_TIMEOUT)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        PROC[0] = None
        t.join(timeout=5)

    return {"exit_code": proc.returncode,
            "found_key": found_key,
            "effective_keys": stats["effective"],
            "hang": stats["hang"],
            "lease_lost": stats["lease_lost"],
            "solved": stats["solved"],
            "fatal": stats["fatal"],
            "output": buf}


# ─────────────────────────────────────────────────────────────
# 主循环
# ─────────────────────────────────────────────────────────────

stop = threading.Event()
sigint_count = [0]
PROC = [None]   # 当前运行中的 VanitySearch 进程（供第二次 Ctrl+C 强杀）


def on_sigint(sig, frame):
    sigint_count[0] += 1
    if sigint_count[0] == 1:
        log("Ctrl+C：转发给 VanitySearch 优雅退出并上报精确断点（再按一次立即退出）")
        stop.set()
    else:
        log("Ctrl+C 再次：立即退出")
        if PROC[0] is not None:
            try:
                PROC[0].kill()
            except OSError:
                pass
        os._exit(130)


def startup():
    """启动连接：GET /api/status，失败每 2s 重试，上限 90s。"""
    t0 = time.time()
    while True:
        try:
            st = get_status()
            if st:
                addr = (st.get("puzzle") or {}).get("address")
                if addr and addr != TARGET_ADDRESS:
                    log("!! 警告：hub puzzle 地址 %s ≠ 配置 %s" % (addr, TARGET_ADDRESS))
                if (st.get("meta") or {}).get("solved"):
                    log("puzzle 已被其他 worker 命中（meta.solved=true），退出")
                    sys.exit(0)
                return st
        except HubError:
            pass
        if time.time() - t0 > STARTUP_RETRY:
            log("启动连接超时（%.0fs），退出" % STARTUP_RETRY)
            sys.exit(1)
        time.sleep(2.0)


def main():
    """入口：FatalError 统一在这里收口退出——**包括 watchdog 子线程交回来的那些**
    （子线程里 sys.exit 杀不掉进程，见 FatalError 的 docstring）。"""
    try:
        run()
    except FatalError as e:
        log("!! 致命错误，退出：%s" % e)
        sys.exit(1)


def run():
    global WIRE_ID
    signal.signal(signal.SIGINT, on_sigint)
    if not os.path.isfile(VANITY_EXE):
        log("找不到 VanitySearch.exe：%s" % VANITY_EXE)
        sys.exit(1)

    log("nick=%s hub=%s target=%s" % (WORKER_ID, HUB_URL, TARGET_ADDRESS))
    log("exe=%s gpu=%s rotate=2^%d capability=%d"
        % (VANITY_EXE, USE_GPU, GPU_ROTATE, CAPABILITY))

    startup()
    # 身份门禁：identity.json 存在 → auth 轨（登记 + 解信封拿 hub 公钥 + 业务 v2 信封，
    # WIRE_ID = pubkey）；缺失 → 明文匿名昵称轨（WIRE_ID = 昵称，业务不加密，旧行为）。
    load_identity()
    if AUTH_MODE:
        auth_register()          # 等价 luckfind remote.rs::maybe_authenticate 的登记+解信封
    else:
        WIRE_ID = WORKER_ID      # 匿名昵称：http_json 全程明文（AUTH_MODE=False 天然不包信封）
    st0 = get_status()
    if (st0.get("meta") or {}).get("solved"):
        log("puzzle 已被其他 worker 命中（meta.solved=true），退出")
        return
    if sum(status_counts(st0)) == 0:
        log("nothing to do（pending+running=0），退出")
        return

    log_throttle = 0.0
    zero_advance = 0
    chunk = None
    run_result = None
    while True:
        if stop.is_set():
            break
        try:
            chunk = claim_chunk()
        except SolvedError:
            log("puzzle 已被其他 worker 命中（claim solved=true），退出")
            return
        except HubError as e:
            if time.time() - log_throttle > LOG_THROTTLE:
                log("claim 失败（hub 不可达？）：%s，2s 后重试" % e)
                log_throttle = time.time()
            time.sleep(CLAIM_IDLE)
            continue

        if chunk is None:
            try:
                st = get_status()
                if (st.get("meta") or {}).get("solved"):
                    log("puzzle 已被其他 worker 命中（meta.solved=true），退出")
                    return
                if sum(status_counts(st)) == 0:
                    log("全部 chunk 已完成，退出")
                    return
            except HubError:
                pass
            time.sleep(CLAIM_IDLE)
            continue

        log("claim chunk %d: start=%s end=%s"
            % (chunk.id, chunk.start_hex, chunk.end_hex))

        stop.clear()
        prev_status = read_status()          # 本轮开始前的 status.log（时间戳供判新行）
        base_ts = prev_status[0] if prev_status else 0
        run_result = run_vanity(chunk, stop)
        TOTAL_KEYS[0] += int(run_result["effective_keys"]) \
            if run_result["effective_keys"] else 0

        if run_result["fatal"] is not None:
            # 心跳线程撞上致命错误（hub 身份被替换 / 信封解不开）：exe 已被它 kill，
            # 这里立刻停——**不上报 release/done**（lease 归属已不可信，hub 120s 后按
            # 最后心跳位置回收），更不带着坏状态回 claim 下一块。
            raise run_result["fatal"]

        if run_result["solved"]:
            # 心跳响应 solved=true：watchdog 已终止 exe，断点已无意义，不上报直接退出
            log("puzzle 已被其他 worker 命中，停止扫描，退出")
            return

        if stop.is_set() and run_result["exit_code"] != 0:
            # Ctrl+C 路径：exe 已优雅退出并写入精确 status.log → 读它上报精确断点
            # （每轮新进程从头累计：本轮值 = 本轮实际推进，直接用，不做差值）
            new_status = wait_status_new(base_ts)
            src = "status.log"
            if new_status and new_status[2] == chunk.start_hex:
                actual = new_status[1]
            else:
                src = "Total 2^X"
                actual = int(run_result["effective_keys"] / KEYS_PER_EFFECTIVE) \
                    if run_result["effective_keys"] else 0
            cur, done_ = chunk.advance(actual)
            log("Ctrl+C：实际推进 %d keys（%s），断点 %064x%s"
                % (actual, src, cur, "（扫完）" if done_ else ""))
            try:
                if done_:
                    st = post_done(chunk)
                else:
                    st = post_release(chunk, "%064x" % cur)
                if is_lease_lost(st):
                    log("上报 404/409：lease 已丢，忽略")
                elif done_:
                    log("Ctrl+C 上报成功：chunk %d 扫完，done" % chunk.id)
                else:
                    log("Ctrl+C 上报成功：进度已保存到 %064x" % cur)
            except HubError as e:
                log("!! Ctrl+C 上报失败：%s（hub 120s 后按最后心跳位置回收）" % e)
            sys.exit(130)

        if run_result["exit_code"] == 0:
            # ── 找到（fork 语义：exit 0 = 打印 64-hex 私钥）──
            if run_result["found_key"]:
                os.makedirs(FOUND_DIR, exist_ok=True)
                key_path = os.path.join(FOUND_DIR, TARGET_ADDRESS + ".key")
                with open(key_path, "w") as f:
                    f.write(run_result["found_key"] + "\n")
                # 先打印私钥（hub 不可达时操作员也能立刻看到），再上报 win
                log("[HIT] 找到私钥: %s" % run_result["found_key"])
                log("      已存 %s" % key_path)
            else:
                dump = os.path.join(LOG_DIR, "found_%d.out" % chunk.id)
                with open(dump, "w") as f:
                    f.write(run_result["output"])
                log("!! exit 0 但未解析出私钥，完整输出已存 %s，请人工提取" % dump)
                try:
                    st = post_done(chunk)
                    if is_lease_lost(st):
                        log("done 404/409（lease 已丢），chunk %d 已由 hub 处理" % chunk.id)
                except HubError as e:
                    log("!! done 上报失败：%s" % e)
                return
            try:
                st, body = post_win(chunk, run_result["found_key"])
                if st == 409:
                    # 别的 worker 先命中：无妨，私钥已本地保存
                    log("win 409：puzzle 已被其他 worker 先标记 solved（私钥已本地保存）")
                elif is_lease_lost(st):
                    log("win %d（lease 已丢）：私钥已本地保存，请人工确认" % st)
                elif body.get("solved"):
                    log("win 成功：puzzle 标记 solved，退出")
            except HubError as e:
                log("!! win 上报失败：%s（私钥已本地保存，可手工标记）" % e)
            return

        # ── 未找到 / 崩溃：上报实际推进，回 hub 拿下一个 chunk ──
        # 优先级: status.log（精确）→ Total 2^X 换算（近似）
        new_status = wait_status_new(base_ts)
        src = "status.log"
        if new_status and new_status[2] == chunk.start_hex:
            # exe 每轮为全新进程（Search() 里 counters 从 0 累计）→ status.log 写
            # 的就是本轮从头累计 = 本轮实际推进，直接用（精确）。
            # 注意：不能做 new - base 差值——扫描是确定性的（同 start/同网格/同时长
            # → 每轮累计值几乎相同），差值会≈0 被误判零推进。
            actual = new_status[1]
        else:
            src = "Total 2^X"
            actual = int(run_result["effective_keys"] / KEYS_PER_EFFECTIVE) \
                if run_result["effective_keys"] else 0
        cur, done_ = chunk.advance(actual)
        if run_result["exit_code"] == 1:
            log("chunk %d 未找到。[%s] 实际推进 %d keys，断点 %064x"
                % (chunk.id, src, actual, cur))
        else:
            log("chunk %d 异常退出 code=%d%s：[%s] 实际推进 %d keys，上报到 %064x"
                % (chunk.id, run_result["exit_code"],
                   "（卡死）" if run_result["hang"] else "", src, actual, cur))

        # 零推进防护：exe 无输出（如参数错误）连续 3 轮 → 报错退出，避免死循环重扫
        if actual <= 0:
            zero_advance += 1
            if zero_advance >= 3:
                log("!! 连续 %d 轮零推进（exe 可能无法启动），检查 %s，退出"
                    % (zero_advance, VANITY_EXE))
                sys.exit(1)
        else:
            zero_advance = 0

        if run_result["lease_lost"]:
            log("chunk %d 运行中心跳 404/409：lease 已丢，放弃" % chunk.id)
        elif done_:
            try:
                post_done(chunk)
                log("chunk %d 扫完，done" % chunk.id)
            except HubError as e:
                log("!! done 失败：%s" % e)
        else:
            # 一轮结束：release 把精确断点（start + 实际推进）交还 hub（chunk 回
            # pending、释放 lease），然后重新 claim 新区间（协议 ④a 旋转语义；
            # Rust worker 同款。运行中的 30s 心跳在 watchdog 里已维护 lease）。
            try:
                st = post_release(chunk, "%064x" % cur)
                if is_lease_lost(st):
                    log("release 404/409：chunk %d lease 已丢，放弃" % chunk.id)
                else:
                    log("release 成功：chunk %d 进度已上报到 %064x" % (chunk.id, cur))
            except HubError as e:
                log("!! release 失败：%s（hub 120s 后按最后心跳位置回收）" % e)

        time.sleep(CLAIM_IDLE)

    # ── 退出路径：release 保存断点 ──
    if chunk is not None:
        log("退出：release 当前进度")
        try:
            actual = int(run_result["effective_keys"] / KEYS_PER_EFFECTIVE) \
                if run_result and run_result["effective_keys"] else 0
            st = post_release(chunk, "%064x" % (chunk.start_int + actual))
            if is_lease_lost(st):
                log("release 404/409：lease 已丢，忽略")
            else:
                log("release 成功：进度已保存到 %064x" % (chunk.start_int + actual))
        except HubError as e:
            log("!! release 失败：%s" % e)
    sys.exit(130)


if __name__ == "__main__":
    main()
