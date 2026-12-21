/**
 * 标题栏最右的「按钮轮盘」入口：hover `#wheel-btn` 展开扇形快捷菜单。
 *
 * **每个按钮只需一个 priority 数值**（越大越常用），排布全自动（见 `wheel-core.ts`）：
 * 常用项同时拿到两个“好位置”——落**外圈**（弧长拉开、不拥挤）与圈内**靠右上**（离入口最近）。
 * 插入新按钮就是加一行 [id, priority]，不必管它到底落在第几圈、圈内第几位。
 */
import { createWheel } from "./wheel-core"

/**
 * 轮盘按钮及其优先级（**数值越大越常用**：靠**外圈**且靠圈内**靠右上**（离入口近））。
 *
 * 改顺序 = 改这个数字（同值按数组顺序）；新增按钮插到数组任意位置并给个数值即可。
 * 尺度约定留足空位（10 / 20 / 30…），以后插「比 A 常用、比 B 不常用」的新项时
 * 取中间值就行，不用把现有项重排。
 *
 * 两个维度都由这一个数决定（见 wheel-core 的 priority 语义）：
 * ① 分圈：大的落外圈（弧长拉开，不挤）；
 * ② 圈内位置：大的靠该圈的**右上端**（离入口最近、鼠标移动最短）。
 * 所以一个数就把“常用好点”完整表达出来了，不需要再调别的。
 */
const WHEEL_ITEMS: ReadonlyArray<readonly [id: string, priority: number]> = [
  // 最常用（外圈右上）：主题 → 待办 → 任务
  ["theme-btn", 100],
  ["todo-btn", 94],
  ["tasks-btn", 88],
  // 次常用
  ["settings-btn", 70],
  ["compact-toggle", 64],
  ["approval-skip", 58],
  // 中低频
  ["shortcuts-btn", 40],
  ["groups-btn", 34],
  ["persona-btn", 28], // 拟人：运行态观察，默认 hidden（未启用部署看不到，hidden 项不占弧位）
  // 低频（内圈；内圈弧短，只放这几个就不显拥挤）
  ["export-btn", 16],
  ["import-session-btn", 12],
  ["logout-btn", 8],
]

export function bindWheel() {
  const wheelBtn = document.getElementById("wheel-btn") as HTMLButtonElement | null
  if (!wheelBtn) return
  const item = (id: string, priority: number): { el: HTMLElement; priority: number } | null => {
    const el = document.getElementById(id)
    return el ? { el, priority } : null
  }
  createWheel({
    trigger: wheelBtn,
    items: WHEEL_ITEMS.map(([id, p]) => item(id, p)).filter((x): x is { el: HTMLElement; priority: number } => !!x),
  })
}
