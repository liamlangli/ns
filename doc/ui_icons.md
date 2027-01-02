# UI 图标图集

[ui_icons.ns](../lib/ui_icons.ns) 提供 41 个线条图标。图形、稳定编号、HTML 名称和组件名称保存在同一个 NS 模块。应用启动时把图形绘制成一张透明度图集，运行时用已有的 UI 图集接口绘制区域。原生、Canvas 2D 和 WebGPU 共用图标和颜色参数。

## 在 NS 中使用

```ns
use ui
use ui_icons

let toolbar_icons = 0

fn init_toolbar(r: ref ui_renderer) {
    toolbar_icons = ui_icon_atlas_create(r)
    assert toolbar_icons > 0
}

fn draw_toolbar(r: ref ui_renderer) {
    ui_icon_draw(r, toolbar_icons, UI_ICON_DOWNLOAD, 12.0, 12.0, 20.0, 0xff242424u)
    ui_icon_draw(r, toolbar_icons, ui_icon_id("FolderOpen"), 48.0, 12.0, 20.0, 0xff242424u)
}
```

每个渲染器只需初始化一次。在 `ui_begin_frame` 和 `ui_flush` 或 `ui_flush_overlay` 之间绘制。坐标是图标左上角，尺寸使用 UI 逻辑单位，颜色是 `0xAABBGGRR`。要提前释放图集，可调用 `ui_atlas_destroy(r, toolbar_icons)`。示例见 [Relay 面板控件](../nscode/ns_relay/dashboard/src/controls.ns)。

| 输入 | 解析为 |
| --- | --- |
| `folder-open`、`FolderOpen` | `UI_ICON_FOLDER_OPEN` |
| `person-standing`、`PersonStanding` | `UI_ICON_PERSON_STANDING` |
| `grid`、`grid-3x3`、`Grid3X3` | `UI_ICON_GRID` |
| `undo`、`undo-2`、`Undo2` | `UI_ICON_UNDO` |
| `redo`、`redo-2`、`Redo2` | `UI_ICON_REDO` |

名称区分大小写。`ui_icon_id` 在找不到图标时返回 -1，绘制函数跳过无效编号。可遍历 `0 to UI_ICON_COUNT` 读取 `ui_icon_names[i]` 和 `ui_icon_components[i]`。固定按钮建议直接用常量，动态名称在加载配置时解析一次。

## 与网站共用

从仓库根目录运行 `nsc run tools/export_ui_icons.ns`。生成的 `bin/ui-icons.svg` 可直接打开浏览图标，也可复制到网站静态资源目录，使用同源 SVG 引用。图形继承 CSS 的 `color`。

```html
<svg width="20" height="20" aria-label="打开" style="color:#222">
  <use href="/ui-icons.svg#folder-open"></use>
</svg>
```

图标按名称映射到内置线条图形。网站添加新的图标时，在 NS 图标表末尾追加编号、名称和路径，更新 `UI_ICON_COUNT`，再运行导出工具。导出不访问网络，也不解析第三方图标包。

## 添加图形

每个图标使用 24 × 24 坐标，栅格化为 48 × 48 的格子。整数数组中每对坐标构成折线，`-1` 抬笔，`-2, x, y, r` 画圆环，半径为零画点。例如加号为 `[4, 12, 20, 12, -1, 12, 4, 12, 20]`。保留边缘空隙以免缩放时相邻图标串色。

项目也可使用 `ui_atlas_mask(r, alpha, width, height)` 上传自己的单通道遮罩。`alpha` 是按行排列的 `[u8]`，长度必须等于像素数。成功返回可直接交给 `ui_atlas_draw_region` 的图集编号，失败返回 0。
