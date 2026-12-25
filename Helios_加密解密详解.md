# Helios / masticate 加密与解密过程详解

> 本文描述 `create_agent_task` 原生客户端请求体的 Helios（内部代号 masticate）加密协议，
> 覆盖密钥派生、AES-256-GCM 加/解密、报文封装、请求头构造与端到端闭环验证。
> 文中所有路径、账号、令牌、设备标识均以占位符表示，不含任何个人环境信息。

---

## 1. 协议定位

链路位置：

```text
客户端 harness.dll  ──►  POST /api/agent/v3/create_agent_task
                          （请求体经 Helios 加密，HTTP body 为一段 base64 文本）
                       ──►  上游 agent-v3 服务（SSE 流式响应）
```

同一套加密也用于读图闭环的第二步：

```text
POST /api/agent/v3/commit_toolcall_result   （请求体同样经 Helios 加密）
```

- 明文：UTF-8 编码的 JSON 字符串（任务/消息体）。
- 密文：标准 `application/json` 请求体位置直接放一段 ASCII base64 字符串，不再是可读 JSON。
- 解密所需的全部参数都随请求头下发：`x-request-pin`、`x-requested-at`。
- 服务端用相同的固定主密钥 + 请求头参数还原出明文，因此**客户端与服务端共享同一套对称密钥与派生公式**。

核心公式（加密）：

```text
rand8           = 8 字节密码学随机
rand12          = 12 字节密码学随机（GCM nonce）
pin             = hex(rand8)                      -> x-request-pin
at              = 秒级 Unix 时间戳（十进制字符串） -> x-requested-at
aes_key         = (XOR_MASK XOR rand8) || KEY_TAIL   （32 字节）
AAD             = ascii(str(at))
ciphertext_tag  = AES-256-GCM(key=aes_key, nonce=rand12, plaintext=json, aad=AAD)
                  = ciphertext || tag16
blob            = rand12 || ciphertext_tag
body            = base64(blob)
```

核心公式（解密）：

```text
blob            = base64_decode(body)
nonce           = blob[0:12]
ciphertext_tag  = blob[12:]                      （末 16 字节为 GCM tag）
aes_key         = (XOR_MASK XOR unhex(x-request-pin)) || KEY_TAIL
AAD             = ascii(x-requested-at)
plaintext       = AES-256-GCM-Decrypt(key=aes_key, nonce=nonce, data=ciphertext_tag, aad=AAD)
```

---

## 2. 固定主密钥与常量

从 `harness.dll` 运行时上下文（CTX）还原出的 32 字节固定主密钥，多轮运行一致：

```text
MASTER_KEY = 6195f24ca4d430f8 a4833de7db8dac37 d148a084e7464a35 1ffa68585c16b955
```

拆成两段，各司其职：

| 名称 | 长度 | 值 | 用途 |
|---|---|---|---|
| `XOR_MASK` | 8 B | `6195f24ca4d430f8` | 与每请求随机的 `rand8` 异或，生成动态密钥前 8 字节 |
| `KEY_TAIL` | 24 B | `a4833de7db8dac37d148a084e7464a351ffa68585c16b955` | 固定拼接为密钥后 24 字节 |

长度关系：`8 (XOR_MASK) + 24 (KEY_TAIL) = 32 字节 = AES-256 密钥长度`。

对应二进制数组（C++ 侧）：

```cpp
static const uint8_t MASTER[32] = {
    0x61,0x95,0xf2,0x4c,0xa4,0xd4,0x30,0xf8,  // XOR_MASK (前 8B)
    0xa4,0x83,0x3d,0xe7,0xdb,0x8d,0xac,0x37,
    0xd1,0x48,0xa0,0x84,0xe7,0x46,0x4a,0x35,
    0x1f,0xfa,0x68,0x58,0x5c,0x16,0xb9,0x55   // KEY_TAIL (后 24B)
};
```

对应的静态代码位置（RVA，仅作逆向溯源参考）：

```text
0xc69b740  masticate 主函数：rcx=out, rdx=明文, r8=明文长, r9=CTX
0xeca1d50  getrandom thunk：8B(rand8, pin) / 12B(rand12, nonce)
0xc69ba1b  XOR 派生：buf500[0..7] = CTX[0..7] XOR rand8；buf500[8..31] = CTX[8..31]
0xc69bac9  -> 0xeb6f080 -> vtable[0]=0xeb7cc20 -> 0xeb9c310 (AES-256-GCM / AES-NI)
0xc69bce7  call rax (vtable[1])：rcx=cipher ctx, rdx=状态, r8=nonce12, r9=out, AAD=at 字符串
```

---

## 3. 密钥派生（Key Derivation）

`rand8` 既是请求头 `x-request-pin` 的明文来源，又是动态扰动密钥的随机因子。
派生公式只有一步异或 + 一次拼接：

```python
MASTER_KEY = bytes.fromhex('6195f24ca4d430f8a4833de7db8dac37d148a084e7464a351ffa68585c16b955')
XOR_MASK   = MASTER_KEY[:8]    # 6195f24ca4d430f8
KEY_TAIL   = MASTER_KEY[8:]    # 24B 固定

def derive_key(rand8: bytes) -> bytes:
    assert len(rand8) == 8
    return bytes(a ^ b for a, b in zip(XOR_MASK, rand8)) + KEY_TAIL
```

C++ 等价实现：

```cpp
uint8_t key[32];
for (int i = 0; i < 8; ++i) key[i] = MASTER[i] ^ rand8[i];
std::memcpy(key + 8, MASTER + 8, 24);
```

### 3.1 派生自检向量

以下 5 组为运行时 hook 得到的 `rand8 -> 派生密钥前 8 字节` 对照，可用于验证实现无误：

| rand8 (pin) | 派生 key 前 8B |
|---|---|
| `0c6bca723056e843` | `6dfe383e9482d8bb` |
| `bcbd780dfbec0c3d` | `dd288a415f383cc5` |
| `fdcf561dfa2f11a5` | `9c5aa4515efb215d` |
| `08fa91340de6aa5b` | `696f6378a9329aa3` |
| `ca57d5221eb15ed9` | `abc2276eba656e21` |

校验方式：`0x61 ^ 0x0c = 0x6d`、`0x95 ^ 0x6b = 0xfe`、…… 逐字节满足 `XOR_MASK XOR rand8`。

---

## 4. 加密过程（seal）

### 4.1 逐步分解

1. 生成随机量：`rand8 = random(8)`、`rand12 = random(12)`。
2. 派生密钥：`key = derive_key(rand8)`。
3. 取时间戳：`at = str(int(time.time()))`（秒级 Unix 时间戳，ASCII 字符串）。
4. 构造 AAD：`aad = at.encode('ascii')`。注意 AAD 是**时间戳字符串本身**（例如 `1700000000` 这 10 个 ASCII 字符），而不是它的二进制整数。
5. AES-256-GCM 加密：`ct = AESGCM(key).encrypt(rand12, plaintext, aad)`，输出 `ciphertext || tag16`（tag 为 16 字节，GCM 标准）。
6. 拼接 nonce：`blob = rand12 || ct`（12 字节 nonce 置于密文之前，便于对端解出 nonce）。
7. Base64：`body = base64.b64encode(blob)`，作为 HTTP 请求体。
8. 请求头：`x-request-pin = rand8.hex()`（小写 16 hex），`x-requested-at = at`。

### 4.2 报文字节布局

```text
base64 解码后的 blob：
+--------------+-------------------------------+--------------+
| nonce (12 B) | ciphertext (N B)              | tag (16 B)   |
+--------------+-------------------------------+--------------+
               └────────────── AES-256-GCM 输出 ct ─────────────┘
```

总长度：`12 + len(plaintext) + 16`（GCM 为流模式，密文长度等于明文长度，无填充）。
Base64 后长度：`4 * ceil(blob_len / 3)`。

### 4.3 完整 Python 实现

```python
import base64, os, time
from cryptography.hazmat.primitives.ciphers.aead import AESGCM

MASTER_KEY = bytes.fromhex('6195f24ca4d430f8a4833de7db8dac37d148a084e7464a351ffa68585c16b955')
XOR_MASK   = MASTER_KEY[:8]
KEY_TAIL   = MASTER_KEY[8:]

def derive_key(rand8: bytes) -> bytes:
    assert len(rand8) == 8
    return bytes(a ^ b for a, b in zip(XOR_MASK, rand8)) + KEY_TAIL

def seal(plaintext: bytes, at: int = None, rand8: bytes = None, rand12: bytes = None):
    if at is None:    at = int(time.time())
    if rand8 is None: rand8 = os.urandom(8)
    if rand12 is None: rand12 = os.urandom(12)
    aad = str(at).encode('ascii')
    key = derive_key(rand8)
    ct = AESGCM(key).encrypt(rand12, plaintext, aad)   # ciphertext || tag16
    body = base64.b64encode(rand12 + ct).decode('ascii')
    headers = {
        'x-request-pin': rand8.hex(),
        'x-requested-at': str(at),
    }
    return body, headers
```

### 4.4 C++ 实现（seal）

```cpp
static bool seal(const std::string& plaintext, std::string& bodyB64,
                 std::string& pinHex, std::string& at) {
    auto rand8  = crypto::randomBytes(8);
    auto rand12 = crypto::randomBytes(12);
    uint8_t key[32];
    for (int i = 0; i < 8; ++i) key[i] = MASTER[i] ^ rand8[i];
    std::memcpy(key + 8, MASTER + 8, 24);
    at = std::to_string((long long)std::time(nullptr));
    std::vector<uint8_t> ct;
    if (!crypto::aes256GcmEncrypt(key, rand12.data(),
                                  (const uint8_t*)plaintext.data(), plaintext.size(),
                                  (const uint8_t*)at.data(), at.size(), ct))
        return false;
    // blob = nonce12 || ciphertext || tag16
    std::vector<uint8_t> blob;
    blob.reserve(12 + ct.size());
    blob.insert(blob.end(), rand12.begin(), rand12.end());
    blob.insert(blob.end(), ct.begin(), ct.end());
    bodyB64 = crypto::base64Encode(blob);
    static const char* hx = "0123456789abcdef";
    pinHex.clear(); pinHex.reserve(16);
    for (uint8_t b : rand8) { pinHex.push_back(hx[b >> 4]); pinHex.push_back(hx[b & 15]); }
    return true;
}
```

---

## 5. 解密过程（unseal）

解密是加密的严格逆过程，是分析抓包、还原明文 JSON、复现请求的核心。

### 5.1 逐步分解

1. 从请求头取 `pin_hex = x-request-pin`、`at = x-requested-at`。
2. Base64 解码请求体：`raw = base64.b64decode(body)`。
3. 拆分：`nonce = raw[:12]`，`ct = raw[12:]`（其中 `ct[-16:]` 为 GCM tag，`ct[:-16]` 为密文）。
4. 派生密钥：`key = derive_key(bytes.fromhex(pin_hex))`。
5. 重建 AAD：`aad = at.encode('ascii')`（必须用请求头里的原始字符串，不能重新取当前时间）。
6. GCM 解密并校验 tag：明文 = `AESGCM(key).decrypt(nonce, ct, aad)`。若 tag 校验失败则抛异常（说明密钥、nonce、AAD 或密文任一不匹配）。
7. 得到 UTF-8 明文 JSON。

### 5.2 完整 Python 实现

```python
def unseal(body_b64: str, pin_hex: str, at: str) -> bytes:
    raw = base64.b64decode(body_b64)
    nonce, ct = raw[:12], raw[12:]
    key = derive_key(bytes.fromhex(pin_hex))
    return AESGCM(key).decrypt(nonce, ct, at.encode('ascii'))

# 按抓包参数确定性重加密（用于逐字节比对）
def encrypt(plaintext: bytes, pin_hex: str, at: str, nonce: bytes = None) -> str:
    if nonce is None:
        nonce = os.urandom(12)
    key = derive_key(bytes.fromhex(pin_hex))
    ct = AESGCM(key).encrypt(nonce, plaintext, at.encode('ascii'))
    return base64.b64encode(nonce + ct).decode('ascii')

decrypt = unseal
```

### 5.3 关键正确性约束

- **AAD 绑定时间戳**：`x-requested-at` 必须参与 AAD，且用服务端收到的字符串原文；改时间戳会导致 tag 校验失败。
- **nonce 前置**：base64 解码后前 12 字节就是 nonce，不单独放在请求头里。
- **pin 即 rand8**：`x-request-pin` 的 hex 解码结果直接参与 `XOR_MASK XOR rand8`，不是额外随机量。
- **tag 位置**：`AESGCM.encrypt` 输出把 16 字节 tag 附在密文末尾，因此 `ct = raw[12:]` 已包含 tag，无需单独切出。
- **确定性复现**：固定 `pin_hex`、`at`、`nonce` 三者再加密，输出 body 应与原抓包逐字节一致（闭环判据）。

---

## 6. AES-256-GCM 底层实现（NIST SP800-38D）

C++ 侧未使用 CNG 的 GCM 模式（该环境下 `BCRYPT_CHAIN_MODE_GCM` 单次调用不稳定，返回 `0xc000000d` 或崩溃），
而是采用「CNG AES-256 单块 ECB 作为 AES 原语 + 手工 GHASH/CTR」实现，已与 Python `cryptography.AESGCM` 逐字节比对通过。
下面给出加/解密共用的底层原理，便于在无 AESGCM 库时自行实现或核验。

### 6.1 基本量

```text
H  = AES_K(0^128)                       # 哈希子密钥，K 为 32B aes_key
J0 = nonce(12B) || 0x00000001           # 16B 初始计数块
inc32(X)                                # 仅对 X 的低 32 位（字节 12..15）加一
```

### 6.2 CTR 加密 / 解密（流模式，加解对称）

```text
ctr = inc32(J0)
for 每个 16B 明文块 P_i:
    S_i = AES_K(ctr)                    # 密钥流块
    C_i = P_i XOR S_i                   # 末块按实际长度截断
    ctr = inc32(ctr)
```

由于 XOR 对称，解密时对密文块执行同样的 `C_i XOR AES_K(ctr)` 即得明文，且 `inc32` 序列必须与加密一致（从 `inc32(J0)` 开始）。

### 6.3 GHASH 认证（GF(2^128) 乘法）

在 `GF(2^128)`（模多项式 `x^128 + x^7 + x^2 + x + 1`，对应约化常数 `0xe1`）中：

```text
Y = 0^128
# 依次吸收 AAD 与密文，每块 16B，末块零填充到 16B
for blk in pad16(AAD) || pad16(C):
    Y = (Y XOR blk) · H
# 吸收长度块：64bit len(AAD) || 64bit len(C)，均为比特数（大端）
Y = (Y XOR (bitlen(AAD) || bitlen(C))) · H
GHASH = Y
```

`gcmGfMul` 即实现 `Y · H` 的 128 位移位异或乘法：

```cpp
static void gcmGfMul(uint8_t x[16], const uint8_t y[16]) {
    uint8_t z[16] = {0}, v[16];
    std::memcpy(v, y, 16);
    for (int i = 0; i < 128; ++i) {
        if (x[i / 8] & (0x80 >> (i % 8)))
            for (int j = 0; j < 16; ++j) z[j] ^= v[j];
        uint8_t lsb = v[15] & 1;
        for (int j = 15; j > 0; --j) v[j] = (uint8_t)((v[j] >> 1) | (v[j - 1] << 7));
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1;
    }
    std::memcpy(x, z, 16);
}
```

### 6.4 认证标签 tag 的生成与校验

```text
tag = GHASH_H(AAD, C) XOR AES_K(J0)
```

- **加密**：算出 `tag` 附在密文末尾输出 `ciphertext || tag`。
- **解密**：用收到的密文块与 AAD 重算 `GHASH_H(AAD, C) XOR AES_K(J0)`，与 `ct[-16:]` 做常量时间比较；一致才认为密文未被篡改并输出 CTR 解密结果，否则认证失败。

C++ 加密端完整实现：

```cpp
bool aes256GcmEncrypt(const uint8_t key[32], const uint8_t nonce[12],
                      const uint8_t* in, size_t len,
                      const uint8_t* aad, size_t aadLen,
                      std::vector<uint8_t>& out) {
    Aes256Block aes;
    if (!aes.init(key)) return false;
    uint8_t zero[16] = {0}, H[16];
    if (!aes.block(zero, H)) return false;
    uint8_t J0[16] = {0};
    std::memcpy(J0, nonce, 12);
    J0[15] = 1;
    uint8_t ctr[16];
    std::memcpy(ctr, J0, 16);
    gcmInc32(ctr);
    out.resize(len);
    for (size_t i = 0; i < len; i += 16) {
        uint8_t ks[16];
        if (!aes.block(ctr, ks)) { out.clear(); return false; }
        size_t n = (len - i < 16) ? (len - i) : 16;
        for (size_t j = 0; j < n; ++j) out[i + j] = in[i + j] ^ ks[j];
        gcmInc32(ctr);
    }
    uint8_t gh[16], ej0[16];
    gcmGhash(gh, H, aad, aadLen, out.data(), len);
    aes.block(J0, ej0);
    for (int j = 0; j < 16; ++j) gh[j] ^= ej0[j];
    out.insert(out.end(), gh, gh + 16);
    return true;
}
```

> 解密端在同一套 `H / J0 / inc32 / gcmGhash` 基础上：先按 6.2 对 `ct[:-16]` 做 CTR 还原明文，
> 再按 6.4 用 `ct[:-16]` 与 AAD 重算 tag 并与 `ct[-16:]` 比较。实际项目中解密直接调用
> `AESGCM(key).decrypt(nonce, ct, aad)`（Python `cryptography` 或等价库），内部即上述标准流程。

---

## 7. 请求头与动态头

### 7.1 加密直接相关的头

| 头 | 生成规则 | 解密中的作用 |
|---|---|---|
| `x-request-pin` | `rand8.hex()`，8B 随机转 16 位小写 hex | 还原 `rand8` → 派生 AES 密钥前 8B |
| `x-requested-at` | `str(int(time.time()))`，秒级时间戳 | 派生 AAD，用于 GCM 认证 |
| `x-requested-at-ms` | 毫秒级时间戳 | 链路追踪，不参与解密 |

### 7.2 头模板与鉴权覆盖

请求携带一份从原生抓包导出的完整头模板（约 47 项），模板中的静态 JWT 会过期，每次请求用当前账户真实凭证覆盖：

```text
authorization : Cloud-IDE-JWT <accessToken>
x-ide-token   : <accessToken>
x-device-id   : <deviceId>
x-machine-id  : <machineId 或 "0">
content-length: 由加密后 body 长度重算（移除模板旧值）
```

### 7.3 每请求动态生成的追踪头

```text
trace        = 32 位 hex（UUID 去连字符）
span         = 16 位 hex
x-custom-trace-id   = trace
traceparent         = 00-<trace>-<span>-01
x-flow-traceparent  = 04-<trace>-<span>-01
x-tt-trace-id       = 00-<trace[:16]>-<span>-01
x-trae-request-id   = req_ + 24 位 hex
x-request-id        = req_ + UUID
```

### 7.4 遥测 / 风控头（x-helios、x-medusa）

这两个头是客户端 TTNet 侧每请求动态生成的遥测头。服务端实测不校验其内容（换值或删除均能 HTTP 200 返回完整 SSE），
但固定照抄同一份抓包值会留下「重复静态值」指纹。故按多份真实抓包归纳的结构每请求动态生成，长度、固定标记与头部形态与客户端一致且永不重复：

```text
x-helios = base64( u32_le(5000..30000) || rand32 )          = 36 B  -> 48 字符
x-medusa = base64( 24B 动态结构头 || rand569 || ff 00 00 )  = 596 B -> 796 字符
```

其中 `x-medusa` 的头尾含跨抓包恒定的结构标记字节（如索引 2=`0x2c`、3=`0x6b`、593=`0xff`、594=`0x00`、595=`0x00` 等），
以及若干半固定取值区间（如索引 0∈{1,2,3}、1=`0xcc`、4∈{0xf5..0xf7}、5=`0x24` 等），其余为随机体。

---

## 8. 端到端闭环验证

用一份真实抓包（明文 JSON 已被 Helios 加密为 body，头中含 `pin` 与 `at`）验证：

```python
# 1) 解密：从请求头 + body 还原明文
pt = unseal(body, PIN, AT)
assert pt[:1] == b'{' and b'conversation_id' in pt[:80]

# 2) 用相同 pin/at/nonce 确定性重加密，逐字节比对
raw    = base64.b64decode(body)
re_enc = encrypt(pt, PIN, AT, nonce=raw[:12])
assert re_enc == body, 'round-trip mismatch'
```

通过判据：

1. 解密结果以 `{` 开头，为合法 JSON，含 `conversation_id` 等任务字段；
2. 以相同 `pin`、`at`、`nonce` 重加密得到的 body 与原抓包 **逐字节完全一致**；
3. 5 组 hook 派生向量全部通过（见 3.1）。

上述三点同时成立，说明密钥派生、AAD、GCM 参数、nonce 位置与 base64 封装全部与原生客户端一致。

---

## 9. 开关与运行参数

| 开关文件（与 exe 同目录） | 取值 | 效果 |
|---|---|---|
| `helios_encrypt.txt` | 缺省 / 非 `0` | 启用 Helios 加密（默认） |
| `helios_encrypt.txt` | `0` | 关闭加密，回退明文 JSON 便于对照调试 |
| `helios_headers.json` | 头模板 JSON | 提供原生头清单，动态头由代码重算 |
| `raw_rules_off.txt` | `0` / 缺省 | 维持原始规则注入行为 |

---

## 10. 一页速查

```text
加密：
  rand8, rand12 = urandom(8), urandom(12)
  key  = (6195f24ca4d430f8 XOR rand8) || a4833de7db8dac37d148a084e7464a351ffa68585c16b955
  aad  = ascii(str(at))
  ct   = AES-256-GCM(key, rand12, plaintext, aad)     # ciphertext || tag16
  body = base64(rand12 || ct)
  header: x-request-pin = rand8.hex(), x-requested-at = str(at)

解密：
  raw   = base64_decode(body)
  nonce = raw[:12]; ct = raw[12:]
  key   = (6195f24ca4d430f8 XOR unhex(x-request-pin)) || KEY_TAIL
  aad   = ascii(x-requested-at)
  plain = AES-256-GCM-Decrypt(key, nonce, ct, aad)
```
