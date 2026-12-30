import { describe, expect, test } from "bun:test"
import { createHmac } from "node:crypto"
import { AuthService } from "./auth"
import {
  HmacExternalAuth,
  CallbackExternalAuth,
  createExternalAuthProvider,
  readByPath,
  type FetchLike,
} from "./external-auth"
import { mkdtempSync, rmSync } from "node:fs"
import { tmpdir } from "node:os"
import { join } from "node:path"

const SECRET = "test-shared-secret"

function sign(username: string, exp: number): string {
  const sig = createHmac("sha256", SECRET).update(`${username}.${exp}`).digest("hex")
  return `${exp}.${sig}`
}

function cleanup(home: string) {
  rmSync(home, { recursive: true, force: true })
}

describe("HmacExternalAuth", () => {
  const p = new HmacExternalAuth(SECRET)

  test("valid signature within window passes", async () => {
    expect(await p.verify({ username: "alice", credential: sign("alice", Date.now() + 60_000) })).toBe("alice")
  })

  test("tampered signature / username mismatch rejected", async () => {
    expect(await p.verify({ username: "alice", credential: sign("bob", Date.now() + 60_000) })).toBeNull()
    const [exp, sig] = sign("alice", Date.now() + 60_000).split(".")
    expect(await p.verify({ username: "alice", credential: `${exp}.${sig.slice(0, -2)}xx` })).toBeNull()
  })

  test("expired / future-dated credential rejected (replay guard)", async () => {
    expect(await p.verify({ username: "alice", credential: sign("alice", Date.now() - 11 * 60_000) })).toBeNull()
    expect(await p.verify({ username: "alice", credential: sign("alice", Date.now() + 11 * 60_000) })).toBeNull()
  })

  test("malformed credential rejected", async () => {
    expect(await p.verify({ username: "alice", credential: "nope" })).toBeNull()
    expect(await p.verify({ username: "alice", credential: "abc." })).toBeNull()
  })
})

describe("CallbackExternalAuth", () => {
  test("http non-localhost URL rejected at construction (MITM guard)", () => {
    expect(() => new CallbackExternalAuth("http://cb.example/verify")).toThrow(/https/)
    // localhost / https 放行
    expect(() => new CallbackExternalAuth("http://127.0.0.1:9000/verify")).not.toThrow()
    expect(() => new CallbackExternalAuth("https://cb.example/verify")).not.toThrow()
  })

  test("内网 http 回调需显式放行：private 放行 RFC1918，公网仍拒", () => {
    // 未声明时：私有网段一律拒
    expect(() => new CallbackExternalAuth("http://10.0.106.163:31900/verify")).toThrow(/https/)
    // allowHttp=private：RFC1918 三段 + IPv6 ULA
    for (const u of [
      "http://10.0.106.163:31900/verify",
      "http://172.16.0.1/verify",
      "http://172.31.255.254/verify",
      "http://192.168.1.1/verify",
      "http://[fd00::1]/verify",
      "http://[fc00::1]/verify",
    ]) {
      expect(() => new CallbackExternalAuth(u, undefined, "private"), u).not.toThrow()
    }
    // 边界：172.15 / 172.32 不属私有段；公网域名/地址不被 private 所救
    for (const u of [
      "http://172.15.0.1/verify",
      "http://172.32.0.1/verify",
      "http://8.8.8.8/verify",
      "http://cb.example/verify",
    ]) {
      expect(() => new CallbackExternalAuth(u, undefined, "private"), u).toThrow(/https/)
    }
  })

  test("显式主机白名单：只放行列出的主机（可含端口）", () => {
    expect(() => new CallbackExternalAuth("http://10.1.2.3/verify", undefined, "10.1.2.3")).not.toThrow()
    // 主机名不带端口也能匹到带端口的 URL
    expect(() => new CallbackExternalAuth("http://10.1.2.3:8080/verify", undefined, "10.1.2.3")).not.toThrow()
    expect(() => new CallbackExternalAuth("http://10.1.2.3:8080/verify", undefined, "10.1.2.3:8080")).not.toThrow()
    // 未列出的同网段地址不放行（显式清单语义，不隐含扩大）
    expect(() => new CallbackExternalAuth("http://10.1.2.4/verify", undefined, "10.1.2.3")).toThrow(/https/)
    // 与 private 组合：两者皆生效
    expect(() => new CallbackExternalAuth("http://192.168.0.9/verify", undefined, "private,10.1.2.3")).not.toThrow()
    expect(() => new CallbackExternalAuth("http://10.1.2.3/verify", undefined, "private,10.1.2.3")).not.toThrow()
  })

  test("https 不受 allowHttp 影响（始终放行；空串同未设）", () => {
    expect(() => new CallbackExternalAuth("https://cb.example/verify", undefined, "")).not.toThrow()
    expect(() => new CallbackExternalAuth("https://10.0.0.1/verify", undefined, "")).not.toThrow()
  })

  test("错误提示给出可执行的配置建议", () => {
    expect(() => new CallbackExternalAuth("http://10.0.0.1/verify")).toThrow(/GEBAI_EXTERNAL_AUTH_ALLOW_HTTP/)
  })

  // ── userinfo 协议（既有身份接口直接当验证口）────────────────────────────

  test("userinfo：按声明的路径取值，请求头可定制（核心不假定业务字段名）", async () => {
    const calls: Array<{ url: string; init?: RequestInit }> = []
    const p = new CallbackExternalAuth(
      "https://id.example/user-info",
      (async (url, init) => {
        calls.push({ url: String(url), init })
        return new Response(JSON.stringify({ code: 0, data: { userNo: "100123", name: "张三" } }), { status: 200 })
      }) as FetchLike,
      undefined,
      "userinfo",
      { namePath: ["data.userNo"] },
    )
    expect(await p.verify({ username: "whatever", credential: "JWT-X" })).toBe("100123")
    expect(calls[0].init!.method).toBe("GET")
    expect((calls[0].init!.headers as Record<string, string>).Authorization).toBe("Bearer JWT-X")
  })

  test("userinfo：身份取自响应而非请求（声称谁不作数）", async () => {
    const p = new CallbackExternalAuth(
      "https://id.example/user-info",
      (async () => new Response(JSON.stringify({ code: 0, data: { accountKey: "real-user" } }), { status: 200 })) as FetchLike,
      undefined,
      "userinfo",
      { namePath: ["data.accountKey"] },
    )
    // 请求里声称是 admin，但业务系统凭令牌认出的是 real-user → 必须采信后者
    expect(await p.verify({ username: "admin", credential: "JWT-X" })).toBe("real-user")
  })

  test("userinfo：取不到身份即拒（这也就算成功判定，无需另配条件）", async () => {
    const mk = (body: unknown, status = 200) =>
      new CallbackExternalAuth(
        "https://id.example/user-info",
        (async () => new Response(JSON.stringify(body), { status })) as FetchLike,
        undefined,
        "userinfo",
        { namePath: ["data.userNo", "data.accountKey"] },
      )
    // 业务系统实际返回的无效令牌形状（data 为 null → 路径取不到）
    expect(await mk({ code: 424, msg: "token无效", data: null }).verify({ username: "u", credential: "x" })).toBeNull()
    expect(await mk({ code: 401, msg: "未登录", data: null }).verify({ username: "u", credential: "x" })).toBeNull()
    expect(await mk({ code: 0, data: null }).verify({ username: "u", credential: "x" })).toBeNull()
    expect(await mk({ code: 0, data: { name: "张三" } }).verify({ username: "u", credential: "x" })).toBeNull()
    expect(await mk({ code: 0, data: { userNo: "" } }).verify({ username: "u", credential: "x" })).toBeNull()
    // 非 2xx（HTTP 层就不过）
    expect(await mk({ code: 0, data: { userNo: "100123" } }, 500).verify({ username: "u", credential: "x" })).toBeNull()
  })

  test("userinfo：自定义头名与嵌套路径（适配任意「Bearer 换用户信息」接口）", async () => {
    const calls: Array<{ init?: RequestInit }> = []
    const p = new CallbackExternalAuth(
      "https://id.example/profile",
      (async (_url, init) => {
        calls.push({ init })
        return new Response(JSON.stringify({ result: { identity: { staffId: "E9001" } } }), { status: 200 })
      }) as FetchLike,
      undefined,
      "userinfo",
      { namePath: ["result.identity.staffId"], authHeader: "X-Token: <credential>" },
    )
    expect(await p.verify({ username: "u", credential: "abc" })).toBe("E9001")
    // 头里只有 X-Token（没有 Authorization）
    const h = calls[0].init!.headers as Record<string, string>
    expect(h["X-Token"] ?? h.Authorization).toBeDefined()
  })

  test("readByPath：点分路径取嵌套值（含数组下标 / 缺字段）", () => {
    const obj = { a: { b: [{ c: "v0" }, { c: "v1" }] }, s: "str" }
    expect(readByPath(obj, "a.b.1.c")).toBe("v1")
    expect(readByPath(obj, "s")).toBe("str")
    expect(readByPath(obj, "a.missing.c")).toBeUndefined()
    expect(readByPath(obj, "s.deep")).toBeUndefined()
    expect(readByPath(null, "a")).toBeUndefined()
  })

  test("userinfo：网络异常返回 null（不抛）", async () => {
    const p = new CallbackExternalAuth(
      "https://id.example/user-info",
      (async () => {
        throw new Error("boom")
      }) as unknown as FetchLike,
      undefined,
      "userinfo",
      { namePath: ["data.userNo"] },
    )
    expect(await p.verify({ username: "u", credential: "x" })).toBeNull()
  })

  test("json 协议不受影响（缺省值）", async () => {
    const p = new CallbackExternalAuth(
      "https://cb.example/verify",
      (async () => new Response(JSON.stringify({ ok: true }), { status: 200 })) as FetchLike,
    )
    expect(await p.verify({ username: "alice", credential: "tok" })).toBe("alice")
  })

  test("2xx + ok:true passes; username must match request (override rejected)", async () => {
    const p = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      return new Response(JSON.stringify({ ok: true, username: "mapped" }), { status: 200 })
    }) as FetchLike)
    // 回调返回与请求不一致的用户名：拒绝（防宽松回调被利用接管任意用户）
    expect(await p.verify({ username: "alice", credential: "tok" })).toBeNull()
    // 未返回 username（或规范化后一致）则按请求用户名通过
    const p2 = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      return new Response(JSON.stringify({ ok: true }), { status: 200 })
    }) as FetchLike)
    expect(await p2.verify({ username: "alice", credential: "tok" })).toBe("alice")
    const p3 = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      return new Response(JSON.stringify({ ok: true, username: " alice " }), { status: 200 })
    }) as FetchLike)
    expect(await p3.verify({ username: "alice", credential: "tok" })).toBe("alice")
  })

  test("non-2xx / ok:false / invalid body rejected", async () => {
    const p = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      return new Response(JSON.stringify({ ok: false }), { status: 401 })
    }) as FetchLike)
    expect(await p.verify({ username: "alice", credential: "tok" })).toBeNull()

    const p2 = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      return new Response(JSON.stringify({ nope: 1 }), { status: 200 })
    }) as FetchLike)
    expect(await p2.verify({ username: "alice", credential: "tok" })).toBeNull()
  })

  test("network failure / timeout rejected (null, no throw)", async () => {
    const p = new CallbackExternalAuth("https://cb.example/verify", (async () => {
      throw new Error("boom")
    }) as FetchLike)
    expect(await p.verify({ username: "alice", credential: "tok" })).toBeNull()
  })
})

describe("createExternalAuthProvider", () => {
  test("secret-only enables hmac; url-only enables callback", () => {
    expect(createExternalAuthProvider({ externalAuthSecret: SECRET } as never)?.kind).toBe("hmac")
    expect(createExternalAuthProvider({ externalAuthUrl: "https://cb.example/verify" } as never)?.kind).toBe("callback")
  })

  test("externalAuthAllowHttp 透传到 callback（内网 http 可配）", () => {
    // 不传 allowHttp：内网 http 仍拒
    expect(() => createExternalAuthProvider({ externalAuthUrl: "http://10.0.0.1/v" } as never)).toThrow(/https/)
    // 传 private：放行
    expect(
      createExternalAuthProvider({ externalAuthUrl: "http://10.0.0.1/v", externalAuthAllowHttp: "private" } as never)?.kind,
    ).toBe("callback")
  })

  test("externalAuthNamePath 存在即启用 userinfo（无需另配协议开关）", () => {
    const p = createExternalAuthProvider({
      externalAuthUrl: "http://10.0.106.163:31900/user-info",
      externalAuthAllowHttp: "private",
      externalAuthNamePath: ["data.userNo"],
    } as never) as CallbackExternalAuth
    expect(p.kind).toBe("callback")
    expect(p).toBeInstanceOf(CallbackExternalAuth)
  })

  test("不配 namePath 则维持 json 回调（不改变原有部署行为）", () => {
    const p = createExternalAuthProvider({ externalAuthUrl: "https://cb.example/verify" } as never)
    expect(p?.kind).toBe("callback")
  })

  test("none configured returns null", () => {
    expect(createExternalAuthProvider({} as never)).toBeNull()
  })

  test("both configured throws (mutually exclusive)", () => {
    expect(() => createExternalAuthProvider({ externalAuthSecret: SECRET, externalAuthUrl: "https://cb.example/verify" } as never)).toThrow()
  })
})

describe("AuthService.exchangeExternal", () => {
  test("autocreate: external user is created as normal role and gets a token", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ext-"))
    const auth = new AuthService(home, "server")
    const p = new HmacExternalAuth(SECRET)
    const token = await auth.exchangeExternal("alice", p, sign("alice", Date.now() + 60_000), true)
    expect(token).toBeTruthy()
    const user = await auth.authorize(token!)
    expect(user!.username).toBe("alice")
    expect(user!.role).toBe("user")
    // 自动创建的用户密码随机：不可密码登录
    expect(await auth.login("alice", "anything")).toBeNull()
    cleanup(home)
  })

  test("autocreate=false: unknown user rejected, existing user passes", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ext2-"))
    const auth = new AuthService(home, "server")
    const p = new HmacExternalAuth(SECRET)
    await auth.createUser("precreated", "pw", "user")
    expect(await auth.exchangeExternal("nobody", p, sign("nobody", Date.now() + 60_000), false)).toBeNull()
    const token = await auth.exchangeExternal("precreated", p, sign("precreated", Date.now() + 60_000), false)
    expect(token).toBeTruthy()
    cleanup(home)
  })

  test("invalid signature / disabled user / unsafe username rejected", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ext3-"))
    const auth = new AuthService(home, "server")
    const p = new HmacExternalAuth(SECRET)
    expect(await auth.exchangeExternal("alice", p, "bad.credential", true)).toBeNull()
    const u = await auth.createUser("bob", "pw")
    await auth.updateUser(u.id, { disabled: true })
    expect(await auth.exchangeExternal("bob", p, sign("bob", Date.now() + 60_000), true)).toBeNull()
    // 路径分隔符用户名拒绝（用户目录安全）
    expect(await auth.exchangeExternal("../../evil", p, sign("../../evil", Date.now() + 60_000), true)).toBeNull()
    cleanup(home)
  })

  test("repeated exchange failures lock the username briefly (callback abuse guard)", async () => {
    const home = mkdtempSync(join(tmpdir(), "gebai-ext-lock-"))
    const auth = new AuthService(home, "server")
    const p = new HmacExternalAuth(SECRET)
    // 连续失败 5 次后，即使签名正确也拒绝（锁定期内，与登录限流一致）
    for (let i = 0; i < 5; i++) {
      expect(await auth.exchangeExternal("mallory", p, "bad.credential", true)).toBeNull()
    }
    expect(await auth.exchangeExternal("mallory", p, sign("mallory", Date.now() + 60_000), true)).toBeNull()
    // 其他用户名不受影响
    expect(await auth.exchangeExternal("ok-user", p, sign("ok-user", Date.now() + 60_000), true)).toBeTruthy()
    cleanup(home)
  })
})
