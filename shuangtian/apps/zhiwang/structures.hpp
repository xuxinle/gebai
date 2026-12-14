#pragma once

/// 织网（zhiwang）· **二十个网络结构原型**（结构目录）。
///
/// ## 为什么要有这张目录
///
/// 织网的网络结构由几维共同决定：层宽、环（回边对数）、跨层跳跃边、稀疏化、
/// 曲线控制点数、展开步数、逐层激活增益。每一维都改变"这个图能表达什么"，
/// 但只留在命令行参数里时，用户得逐个猜数字拼结构。
///
/// 把它们收敛成一张**目录**：每个原型有稳定键名、中文名、一句话特性、
/// 以及可复算的构造规则。CLI（`--structure`）、控制面（`structure` 属性）、
/// 界面按钮与测试读的是**同一张表**——不会出现"文档写一个样、代码建另一个样"。
///
/// ## 原型的共同约定
///
/// - 形状由**任务的输入/输出通道数**决定：`[输入数] + hidden + [输出数]`，
///   于是同一个原型能直接套到不同输入宽度的任务上；
/// - 跳跃边/环都加在层间全连接**之外**；
/// - 恒零边（稀疏化留的旁路、零旁路）是"恒零曲线"，不改变函数，可被剪零边剪掉。

#include <algorithm>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include "curved.hpp"

namespace zhiwang {

/// 一个结构原型的定义。
struct Structure {
  std::string key{};        ///< 稳定键名（CLI / 协议用）
  std::string title{};      ///< 中文名
  std::string character{};  ///< 一句话特性（它凭什么和别的原型不一样）
  std::vector<int> hidden{};  ///< 隐藏层宽度（不含输入/输出层）
  int knots{9};             ///< 每条曲线的控制点数
  int unroll{8};            ///< 展开步数（环的记忆长度）
  int recurrent_pairs{0};   ///< 回边对数（每对 = 写回 + 读回两条边）
  int skip_edges{0};        ///< 跨层跳跃边（恒等初值，真的参与计算）
  int zero_skip_edges{0};   ///< 跨层跳跃边（恒零初值，可剪、不改函数）
  int sparse_mod{0};        ///< >0：相邻层每第 N 条边置零
  float layer_gain_step{0.0f};  ///< 逐层激活增益递变（0 = 不变）
  float loop_gain{0.85f};   ///< 回边曲线的斜率初值
};

/// 二十个结构原型（唯一真相）。顺序 = 界面/列表顺序。
[[nodiscard]] inline auto structure_catalog() -> const std::vector<Structure>& {
  static const std::vector<Structure> catalog = {
      {.key = "feedforward",
       .title = "前馈塔",
       .character = "两层 4 宽的全连接：无环无跳连（基线）",
       .hidden = {4, 4}},
      {.key = "wide",
       .title = "宽浅",
       .character = "单隐层 16 宽：一层里并联铺开",
       .hidden = {16}},
      {.key = "deep",
       .title = "窄深",
       .character = "五层各 3 宽：一级一级串下去",
       .hidden = {3, 3, 3, 3, 3}},
      {.key = "bottleneck",
       .title = "瓶颈",
       .character = "8→1→8：中间只留一个标量，逼出压缩",
       .hidden = {8, 1, 8}},
      {.key = "hourglass",
       .title = "沙漏",
       .character = "6→3→2→3→6：宽进—窄出—再宽出",
       .hidden = {6, 3, 2, 3, 6}},
      {.key = "butterfly",
       .title = "蝶形",
       .character = "8→4→8 对称收放：中间窄两头宽",
       .hidden = {8, 4, 8}},
      {.key = "residual",
       .title = "残差跳连",
       .character = "两层 6 宽 + 2 条跨层跳跃边（恒等初值）",
       .hidden = {6, 6},
       .skip_edges = 2},
      {.key = "dense",
       .title = "密集跳连",
       .character = "三层 5 宽 + 5 条跨层跳跃边",
       .hidden = {5, 5, 5},
       .skip_edges = 5},
      {.key = "zero-bypass",
       .title = "零旁路",
       .character = "两层 6 宽 + 2 条恒零跳跃边（可剪、不改函数；曲线 7 点）",
       .hidden = {6, 6},
       .knots = 7,
       .zero_skip_edges = 2},
      {.key = "loop",
       .title = "单环",
       .character = "两层 6 宽 + 1 对回边（最小记忆单元）",
       .hidden = {6, 6},
       .recurrent_pairs = 1},
      {.key = "dual-loop",
       .title = "双环",
       .character = "两层 6 宽 + 2 对独立回边（两条并行寄存器）",
       .hidden = {6, 6},
       .recurrent_pairs = 2},
      {.key = "ring-chain",
       .title = "环链",
       .character = "三层 3 宽 + 3 对回边串成链（跨层递推）",
       .hidden = {3, 3, 3},
       .recurrent_pairs = 3},
      {.key = "deep-memory",
       .title = "深记忆",
       .character = "两层 4 宽 + 1 对回边，展开 16 步（长记忆）",
       .hidden = {4, 4},
       .unroll = 16,
       .recurrent_pairs = 1},
      {.key = "oscillator",
       .title = "振荡环",
       .character = "两层 4 宽 + 1 对强回授回边（斜率初值 1.25）",
       .hidden = {4, 4},
       .recurrent_pairs = 1,
       .loop_gain = 1.25f},
      {.key = "sparse",
       .title = "稀疏",
       .character = "两层 8 宽：相邻层每第 2 条边置零（一半稀疏）",
       .hidden = {8, 8},
       .sparse_mod = 2},
      {.key = "fine-curve",
       .title = "细曲线",
       .character = "两层 4 宽：每条曲线 21 个控制点（高分辨率）",
       .hidden = {4, 4},
       .knots = 21},
      {.key = "coarse-curve",
       .title = "粗曲线",
       .character = "两层 4 宽：每条曲线 4 个控制点（低保真）",
       .hidden = {4, 4},
       .knots = 4},
      {.key = "rising-gain",
       .title = "递增增益",
       .character = "三层 4 宽：激活增益逐层 +25%",
       .hidden = {4, 4, 4},
       .layer_gain_step = 0.25f},
      {.key = "falling-gain",
       .title = "递减增益",
       .character = "三层 5→4→3 宽：激活增益逐层 −20%",
       .hidden = {5, 4, 3},
       .layer_gain_step = -0.20f},
      {.key = "hybrid",
       .title = "环+跳连",
       .character = "三层 5 宽：1 对回边 + 2 条跨层跳跃边",
       .hidden = {5, 5, 5},
       .recurrent_pairs = 1,
       .skip_edges = 2},
  };
  return catalog;
}

/// 按键名找原型（找不到返回 `nullptr`）。
[[nodiscard]] inline auto find_structure(std::string_view key) -> const Structure* {
  for (const Structure& structure : structure_catalog()) {
    if (structure.key == key) return &structure;
  }
  return nullptr;
}

/// 一行摘要（CLI 列表 / 控制面 `structures` 属性共用）。
[[nodiscard]] inline auto structure_summary(const Structure& structure) -> std::string {
  return std::format("{}={}（{}）", structure.key, structure.title, structure.character);
}

namespace structure_detail {

/// 加一条边并把曲线设成 `gain × 恒等对角线`（`gain == 0` 时就是恒零旁路）。
inline auto add_gain_edge(GraphNet& network, int from, int to, float gain) -> int {
  const int index = network.add_edge(from, to, network.knotted());
  if (index < 0) return -1;
  GraphEdge& edge = network.edges()[static_cast<std::size_t>(index)];
  for (int knot = 0; knot < edge.curve.knot_count(); ++knot) {
    edge.curve.set_knot(knot, edge.curve.knot_x(knot) * gain);
  }
  return index;
}

}  // namespace structure_detail

/// 按结构原型建网。`input_count` / `output_count` 来自任务（形状 = 输入 + hidden + 输出）。
inline auto build_structure(GraphNet& network, const Structure& structure, int input_count,
                            int output_count) -> void {
  std::vector<int> widths{};
  widths.push_back(std::max(input_count, 1));
  for (const int width : structure.hidden) widths.push_back(std::max(width, 1));
  widths.push_back(std::max(output_count, 1));

  network = GraphNet{};
  network.build_feedforward(widths, structure.knots);
  network.set_unroll_steps(structure.unroll);

  const int layers = network.layer_count();
  const int knots = network.knotted();

  // ── 1) 逐层激活增益递变（按层号缩放节点的激活曲线）──
  if (structure.layer_gain_step != 0.0f) {
    for (GraphNode& node : network.nodes()) {
      const float gain = 1.0f + structure.layer_gain_step * static_cast<float>(node.layer);
      for (std::size_t index = 0; index < node.activation.knots().size(); ++index) {
        node.activation.set_knot(static_cast<int>(index),
                                 node.activation.knots()[index] * gain);
      }
    }
  }

  // ── 2) 稀疏化：相邻层间每第 N 条边置零（恒零曲线 → 不参与计算）──
  if (structure.sparse_mod > 0) {
    int seen = 0;
    for (GraphEdge& edge : network.edges()) {
      if (edge.recurrent) continue;
      const int from_layer = network.nodes()[static_cast<std::size_t>(edge.from)].layer;
      const int to_layer = network.nodes()[static_cast<std::size_t>(edge.to)].layer;
      if (to_layer != from_layer + 1) continue;
      ++seen;
      if (seen % structure.sparse_mod == 0) {
        for (int knot = 0; knot < edge.curve.knot_count(); ++knot) {
          edge.curve.set_knot(knot, 0.0f);
        }
      }
    }
  }

  // 每层的节点下标（供跳跃边与环选端点；按层内位置排序，结果确定）
  std::vector<std::vector<int>> by_layer(static_cast<std::size_t>(std::max(layers, 1)));
  for (int index = 0; index < network.node_count(); ++index) {
    const int layer = network.nodes()[static_cast<std::size_t>(index)].layer;
    if (layer >= 0 && layer < layers) {
      by_layer[static_cast<std::size_t>(layer)].push_back(index);
    }
  }

  // ── 3) 跨层跳跃边（恒等初值，真的参与计算）──
  // 候选按「跨得远优先」排：先跨全层的，再逐级缩短；同一对层内按 (from_slot, to_slot) 字典序。
  if (structure.skip_edges > 0 || structure.zero_skip_edges > 0) {
    int placed_skip = 0;
    int placed_zero = 0;
    const int total_skip = structure.skip_edges + structure.zero_skip_edges;
    bool stop = false;
    for (int gap = layers - 1; gap >= 2 && !stop; --gap) {
      for (int from_layer = 0; from_layer + gap < layers && !stop; ++from_layer) {
        const int to_layer = from_layer + gap;
        const auto& from_nodes = by_layer[static_cast<std::size_t>(from_layer)];
        const auto& to_nodes = by_layer[static_cast<std::size_t>(to_layer)];
        for (const int from : from_nodes) {
          for (const int to : to_nodes) {
            const int ordinal = placed_skip + placed_zero;
            if (ordinal >= total_skip) {
              stop = true;
              break;
            }
            if (placed_skip < structure.skip_edges) {
              (void)structure_detail::add_gain_edge(network, from, to, 0.5f);
              ++placed_skip;
            } else {
              // 恒零曲线：加边不改变任何输出（可被「剪零边」剪掉）。
              (void)network.add_edge(from, to, knots);
              ++placed_zero;
            }
          }
          if (stop) break;
        }
      }
    }
  }

  // ── 4) 回边对（每对 = 写回边 + 读回边，跨相邻隐藏层）──
  // 从最后隐藏层往前铺；多对时先各层对轮一遍（链式），再在同层对里换节点槽（并行）。
  if (structure.recurrent_pairs > 0 && layers >= 4) {
    int placed = 0;
    for (int round = 0; placed < structure.recurrent_pairs && round < 64; ++round) {
      bool any = false;
      for (int src_layer = layers - 2; src_layer >= 2 && placed < structure.recurrent_pairs;
           --src_layer) {
        const int dst_layer = src_layer - 1;
        const auto& src_nodes = by_layer[static_cast<std::size_t>(src_layer)];
        const auto& dst_nodes = by_layer[static_cast<std::size_t>(dst_layer)];
        const int capacity = static_cast<int>(std::min(src_nodes.size(), dst_nodes.size()));
        if (round >= capacity) continue;
        const int src = src_nodes[static_cast<std::size_t>(round)];
        const int dst = dst_nodes[static_cast<std::size_t>(round)];
        // 写回：src（靠后层）→ dst（靠前层）＝回边（from.layer >= to.layer）
        (void)structure_detail::add_gain_edge(network, src, dst, structure.loop_gain);
        // 读回：dst → src（向前，普通边）——两条成对，环才真的跨步传状态
        (void)structure_detail::add_gain_edge(network, dst, src, structure.loop_gain);
        ++placed;
        any = true;
      }
      if (!any) break;
    }
  }
}

}  // namespace zhiwang
