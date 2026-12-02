# 主题与面板外观

主题文件是 JSON（内置 `themes/dark.json`；用户主题经 `otter.theme.load` / 配置加载）。
缺失的键一律回退到内置默认值，所以旧主题不会因新增键而改变外观。

## 1. 结构

```json
{
  "name": "dark",
  "styles":   { "panel.background": { "fg": "#181818" }, "...": {} },
  "captures": { "keyword": "keyword", "string": "string" },
  "metrics":  { "panel.border.width": 1 }
}
```

- `styles`：颜色条目（`fg` 十六进制，或 `r/g/b/a` + `bold/italic/underline`）。
- `captures`：tree-sitter capture 名 → `styles` 里的条目名。
- `metrics`：**数值**外观参数（边框宽度等）。非数字条目会被忽略。

## 2. 面板外观键

面板通过 `render::chrome_color` / `chrome_metric` 解析，优先级：

1. `panel.<面板>.<键>`（单个面板）
2. `panel.<键>`（所有面板共享）
3. 内置常量（当前外观）

已接入的面板键：

| 键 | 作用 |
|---|---|
| `panel.background` | 面板共享背景 |
| `panel.files.background` / `.text` / `.selection` | 文件树背景 / 行文字 / 选中带 |
| `panel.output.background` / `.text` | 输出面板背景 / 文字 |
| `panel.editor.gutter.background` / `.gutter.border` | 编辑器行号栏背景 / 分隔线 |
| `panel.border` | 面板之间的接缝颜色（缺省 = `panel.separator` 的旧语义） |
| `panel.separator` | 通用 1px 分隔线（带顶、浮层边框等仍用它） |
| `panel.focus` | 焦点面板的 2px 顶边 |
| `tab.*` | 标签栏（`tab.strip.bg`、`tab.active.bg`、`tab.title`、…） |
| `terminal.*` | 终端 16 色/前景/背景/光标/选区（见 phase15-terminal.md） |
| `markup.heading` / `.code` / `.link` / `.quote` / `.list` / `.rule` | LSP hover/诊断与消息卡里的 Markdown 富文本；省略时用绘制侧兜底色。粗/斜体/删除线由解析器标志施加（独立字体面 + 删除线），不另设颜色键 |

数值键（`metrics`）：

| 键 | 默认 | 范围 | 作用 |
|---|---|---|---|
| `panel.border.width` | 1 | 0–4 | 面板接缝粗细；`0` 隐藏接缝，`2–4` 向面板内侧加粗（布局预留不变，内容不位移） |
| `panel.files.indent` | 12 | ≥0 | 文件树每层缩进（像素） |
| `panel.output.pad` | 4 | ≥0 | 输出面板左侧内边距 |
| `panel.editor.padding` | — | ≥0 | 编辑器正文四边内边距（统一四边） |
| `panel.editor.padding.top` / `.bottom` / `.left` / `.right` | 8 / 4 / 40 / 0 | ≥0 | 单边覆盖，优先于统一值 |

## 3. 自定义示例

```json
{
  "name": "my-theme",
  "styles": {
    "default":            { "fg": "#d8d8d8" },
    "panel.background":   { "fg": "#101014" },
    "panel.files.background": { "fg": "#0c0c10" },
    "panel.files.text":   { "fg": "#b8c4d0" },
    "panel.editor.gutter.border": { "fg": "#303040" },
    "panel.border":       { "fg": "#303040" }
  },
  "metrics": {
    "panel.border.width": 2,
    "panel.files.indent": 16,
    "panel.output.pad": 8,
    "panel.editor.padding": 6
  }
}
```

## 4. 约定

- 键名是**开放集合**：新增面板或新样式时沿用 `panel.<面板>.<键>` 命名，控件只依赖
  `render::chrome_color` 的“专属 → 共享 → 内置”回退，不接受硬编码颜色。与面板无关的
  **语义调色板组**（`diag.*` 诊断、`markup.*` Markdown）是顶层命名空间，不属于
  `panel.*`；它们同样按“主题有则用、无则回退”。
- 每个面板的专属键必须能在缺失时无缝回退，主题作者可以只覆盖想改的那一项。
- 颜色值建议遵循现有对比度（`tree.text` 与 `line.number` 不共用同一灰度，避免面板混在一起）。
