import { chmodSync, existsSync, lstatSync, mkdirSync, readdirSync, writeFileSync } from "node:fs"
import { join } from "node:path"

/**
 * 数据面权限收口（服务模式）。
 *
 * 收口两个面：
 *  - **目录 0700 / 文件 0600**：歌白自建的数据与凭证文件不允许其他主体读；
 *  - **进程 umask 0077**：没有它，上述 chmod 只能覆盖「歌白自己建的那几个路径」，
 *    脚本任意新建的文件（`touch …`）仍按默认 umask 落成 0644/0755。两者必须同时做。
 *
 * **能力边界（实测，不可逾越）**：权限位只约束**不同主体**。同一歌白进程内所有登录用户共用
 * 同一个 OS 用户（容器 `runAsUser` 固定，实测容器内 `ps -eo uid` 只出现一个 uid），
 * 对彼此的文件恒有读写权——**这套机制不能隔离同一容器内的用户**。
 * 它真正防的是：① 同宿主/同节点的**其他进程或其他 uid**（共享卷、旁路容器、运维 shell）；
 * ② 备份/同步工具把 `users/` 当普通目录全量拉走时凭证文件的意外外泄。
 *
 * 用户级隔离只能靠**路径校验守住工具层**（`read`/`write`/`glob` 已做，越界直接拒绝），
 * 而 `sh`/`py`/`js` 是任意代码执行通道、天然绕过校验——在无内核隔离可用时，
 * 唯一可靠的边界是把这些通道限制给可信用户（`role=admin`）或保留审批把关。
 */

/** 进程 umask（POSIX）：只收紧不放松——已有更严的 umask 时保持原样。 */
export function hardenUmask(): void {
  if (process.platform === "win32") return
  try {
    process.umask(0o077)
  } catch {
    /* 极少数环境不允许设置：继续走显式 chmod */
  }
}

/** 创建目录并立即收口为 0700（`mkdir` 的 mode 会被 umask 削弱，故建后显式 chmod）。 */
export function mkdirPrivate(dir: string): void {
  mkdirSync(dir, { recursive: true })
  hardenPath(dir, "dir")
}

/** 写文件并按类型收口（0600/0700）。 */
export function writeFilePrivate(path: string, data: string, isDir = false): void {
  writeFileSync(path, data)
  hardenPath(path, isDir ? "dir" : "file")
}

/** 单路径收口（不做递归）：目录 0700、文件 0600。 */
export function hardenPath(path: string, kind?: "dir" | "file"): void {
  if (process.platform === "win32" || !existsSync(path)) return
  const want = kind === "dir" ? 0o700 : 0o600
  try {
    const st = lstatSync(path)
    if (st.isSymbolicLink()) return
    if ((st.mode & 0o777) !== want) chmodSync(path, want)
  } catch {
    /* 尽力而为 */
  }
}

/** 递归收口：目录 0700、文件 0600（符号链接跳过——不跟随，避免把根外目标改权限）。
 *  服务模式启动时对 `users/` 与 `auth-tokens.json` 跑一次，兼顾历史遗留的宽松权限。 */
export function hardenTree(root: string): { dirs: number; files: number } {
  const out = { dirs: 0, files: 0 }
  if (process.platform === "win32" || !existsSync(root)) return out
  const walk = (dir: string): void => {
    let names: string[]
    try {
      names = readdirSync(dir)
    } catch {
      return
    }
    for (const name of names) {
      const p = join(dir, name)
      let st
      try {
        st = lstatSync(p)
      } catch {
        continue
      }
      if (st.isSymbolicLink()) continue
      try {
        if (st.isDirectory()) {
          if ((st.mode & 0o777) !== 0o700) chmodSync(p, 0o700)
          out.dirs++
          walk(p)
        } else if (st.isFile()) {
          if ((st.mode & 0o777) !== 0o600) chmodSync(p, 0o600)
          out.files++
        }
      } catch {
        /* 尽力而为：个别文件失败不影响其余 */
      }
    }
  }
  try {
    if ((lstatSync(root).mode & 0o777) !== 0o700) chmodSync(root, 0o700)
    out.dirs++
  } catch {
    return out
  }
  walk(root)
  return out
}


