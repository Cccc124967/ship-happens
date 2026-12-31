# Relay 图标

这里保存为 Relay 绘制的 SVG 原稿。顶层是操作图标，[files/](files/) 里是 12 类文件图标。引入第三方图标时，请保留来源与许可说明。

## 文件类型图标

[文件清单](../../ui/workspace.jmn) 使用 [FileTypeIcon](../../ui/file_icon.jmn) 和同一份 `relay_file_icons.h`。图标按 `file.type.kind` 选择，常规清单使用 48 DIP，紧凑清单使用 40 DIP。

正式版的[拖出下载光标](drag/download.svg)复用这 12 份文件原稿的静止图层。构建时去掉动画和命中矩形，给纸张加白色描边，填入 `file` 组，生成 `relay_drag_icons.h`。[Windows 光标](../../src/drag_cursor.cpp)按 56 × 56 DIP 渲染，热点在箭头尖端 (2, 2)。修改箭头位置时同步更新热点。

多文件拖动时，文件图案略向左下移，在右上角显示绿色数量角标。数字及加号直接取自 SVG 路径，2 到 99 显示实际数量，更多显示「99+」。单文件隐藏数量角标。

用 `hover_within` 监听整行或卡片，每次进入时将 `trigger` 加一。在同一行的文件名和操作按钮之间移动不会重新触发。每枚图标独立播放一次，离开时继续回弹，停稳前重新进入不打断动作。Demo 的可聚焦行和卡片也会在获得可见键盘焦点时播放。切到 Demo 的「画廊」可在默认窗口里同时查看 12 个样例。

文件名取 [FileKind](../../src/file_type.h) 的小写形式。每份原稿可单独在支持 SMIL 的浏览器里打开，将鼠标移入图标即可播放。多枚 SVG 放在同一网页时，用独立的 `object` 嵌入，避免 `id` 冲突。

- 参考 [code.svg](files/code.svg) 和 [audio.svg](files/audio.svg)。在 `defs` 和透明的 `hit` 矩形之间，每个顶层 `g` 对应一个图层。一个图层只放一个 `animateTransform`，支持平移、固定中心旋转和围绕指定点的缩放。
- 统一在 0、80、240、360、480ms 放置五个关键帧，首尾为原位。可调整各层的 `values` 和支点。修改整体节奏时同步更新 [构建脚本](../../tools/embed_file_icons.py) 的 `CLOCK` 和 JMN 组件。
- 构建时，脚本从项目内的 SVG 提取静态图层和关键帧，生成 `relay_file_icons.h`。LunaSVG 按需绘制各层，JMN 负责合成与运动。样例文件的内容不会传给图标渲染器。

## 添加操作图标

把文件直接放在此目录，用小写字母开头的英文名，后续可用数字和下划线，例如 `new_folder.svg`。使用 `viewBox="0 0 24 24"`、标准 SVG 命名空间和本地路径图形。文字请转为路径。避免外链和脚本。

构建需要 Python 3.9 或更高版本，只用标准库。CMake 在构建目录生成 `relay_icons.h`，新增、修改或移除文件后重新构建即可。程序已嵌入原稿，运行时无需 Python 或资源文件夹。

```jmn
import "svg_icon.jmn"
import cpp "relay_icons.h"

@View LoadingExample {
    SvgGlyph(icon: station::icons::loading(), size: 32.0f)
}
```

在 `ui/` 以外的视图里按相对路径调整导入。按钮可用 `StationButton(label: "上传文件", icon: station::icons::upload(), motion: .lift)`。保留文字可以让键盘和窄窗口下的操作更清楚。

## 操作图标动画

- 单层 SVG 会整体运动。要让一部分保持静止，把可动部分放在根节点最后一个子元素 `<g id="moving">` 中。分层时保留两边的顶层 `defs` 和 `style`。可参考 `upload.svg` 的托盘和箭头。
- 悬停和键盘焦点由 JMN 驱动。按钮支持 `.lift`、`.drop`、`.turn`、`.unlink`、`.tilt`，按下时单独回弹。
- 循环动画使用 `loading.svg` 的写法。在可动组内直接放一个 `<animateTransform attributeName="transform" type="rotate" from="0 12 12" to="360 12 12" dur="960ms" repeatCount="indefinite"/>`。可将周期改为正数，单位为 `ms` 或 `s`。循环旋转优先于悬停动效。

`tools/embed_icons.py` 把上述居中旋转的周期交给 `SvgGlyph`，由 JMN 播放。LunaSVG 通过 `ImageSource::generated` 按需绘制静态图层，JMN 复用纹理。程序仅支持上述 SVG 动画子集，未实现任意 SMIL、CSS 动画或 JavaScript。该流程只处理项目内的图标，不打开用户上传的 SVG。
