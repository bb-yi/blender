# EEVEE 投射贴花系统开发计划

## 设计目标和现有基础

用 `Empty > Decal` 表示一个带方向的投射盒。每个贴花对象引用一份普通 Surface 材质，多个对象和几何节点实例可以共用它。美术通过 Principled BSDF、贴图和 Attribute 节点制作外观，通过贴花对象指定写入通道、投射范围和叠放顺序。首版面向 EEVEE 主视图和 F12 的不透明 PBR 表面。

现有实现采用 **路线 C，先累积贴花通道，由接收面的标准 Principled 写 GBuffer**。下文的“首版”描述现有五通道工作流。“材质层提案”及其开发阶段描述待实现行为，尤其是新建默认值、法线、发光与底材读取。[投射与排序](../../source/blender/draw/engines/eevee/eevee_decal.cc) · [投射着色器](../../source/blender/draw/engines/eevee/shaders/eevee_surf_decal.bsl.hh) · [接收端合成](../../source/blender/draw/engines/eevee/shaders/eevee_nodetree_lib.bsl.hh)

## 材质层提案

新建贴花时，用户给投射盒指定普通 Principled 材质，连接图像颜色与 Alpha 即可得到完整的油漆层。箭头内部覆盖地面的着色凹凸，边缘由遮罩过渡，箭头外仍是原来的地面。用户想做湿迹时可只写粗糙度，想让同一张贴花适应不同表面时可直接在贴花材质里读底材。所有路径共用一套投射、排序、通道合成和标准延迟光照。

### 新建、接线与接收

1. `Shift+A > Empty > Decal`、显示类型、对象行和 Outliner 过滤统一采用已选定的 **C 号曲面贴标**，轮廓为弯曲的四边形贴纸，中央是实心四角星。使用独立图标资源，保留 UV Project 修改器自己的图标。盒内沿局部 `-Z` 画投射箭头，基点和箭头尖端放在前后两面之间。再在投射面边缘标出 `+Y` 朝上，薄盒也能区分投射方向和图案朝向。沿用 Blender 面吸附和 GN 的 `+Z` 对齐法线约定。[叠加层](../../source/blender/draw/engines/overlay/overlay_empty.hh) · [图标解析](../../source/blender/editors/interface/interface_icons.cc)
2. 贴花对象的 `数据属性 > 贴花 > 写入` 提供“全部、仅颜色、仅粗糙度、仅法向、仅发光”快捷设置。快捷设置直接改写现有通道勾选，手改后显示实际选择。新建默认开启基础色、粗糙度、金属度、法向、高光 IOR 级别、自发光。输入常量、黑色、零值和空插口默认值同样有效。接收面保有六项之外的输入，例如 IOR、涂层和光泽。Alpha 只控制贴花覆盖，底材的可见性与几何深度由接收面负责。[对象面板](../../scripts/startup/bl_ui/properties_data_empty.py) · [Principled 插口](../../source/blender/nodes/shader/nodes/node_shader_bsdf_principled.cc)
3. 接收网格的 `物体属性 > 可见性 > 接收贴花` 作为总开关。关闭时自动合成跳过，接收节点各通道权重为零。接收面可以使用不同的材质响应，同一对象的不同材质槽按像素生效。[物体面板](../../scripts/startup/bl_ui/properties_object.py)
4. 接收材质的 `材质属性 > 设置 > 表面 > 贴花响应` 提供 `Automatic / Custom / Off`。默认 Automatic 按勾选通道自动合成，Custom 将贴花交给接收节点图，Off 禁用自动合成和节点读取。Automatic 和 Custom 共用通道许可。选中投射器时，材质面板显示写入摘要和定位入口，接收控制只在接收上下文显示。共享材质按本次用途解释，避免在贴花上调响应时画面毫无变化。[材质面板](../../scripts/startup/bl_ui/properties_material.py)

### 两个节点与接线示例

**Decal Info（贴花信息）** 放在投射材质。各组插口按用途折叠。只要用户连接投射坐标或参考法线，普通投射流程就能提供数据。只有参与有效输出计算的底材插口才触发额外求值。

| 分组 | 输出 | 含义 |
|---|---|---|
| 投射坐标 | UV、Generated、Depth、Position | XY 平面 UV，盒内 XYZ 映射到 0–1，Depth 沿投射方向从入射面 0 到出射面 1，Position 是命中点世界位置 |
| 投射方向 | Direction、Surface Normal、Tangent、Bitangent、Facing | 世界空间投射方向、接收网格预通道参考法线、投影切线基底、朝向余弦。参考法线排除材质 Bump，保留曲面平滑着色 |
| 范围 | Edge Distance、Screen Size | 距最近盒面相对半尺寸的距离、投射盒屏幕包围矩形的最大轴占比。输出原始量便于自行绘制衰减曲线 |
| 原始底材 | Base Color、Roughness、Metallic、Normal、Specular IOR Level、Emission、Valid | 本帧同一可见采样点上，应用任何贴花前的 Principled 参数。Normal 含接收材质的 Bump / Normal Map，Emission 为线性 HDR 颜色乘强度。Valid 区分有效的零值与缺失数据 |

**Decal Layers（接收贴花）** 放在接收材质。选一个通道，输出 `Value` 和 `Coverage`，按类型提供颜色、浮点或世界空间向量。Value 是按顺序叠好的该通道值，Coverage 是它自己的总权重。Custom 下为每个需要修改的参数接入一个节点，其余原始线路照常工作。以“用节点接管”操作切换 Custom，并为能明确定位的 Principled 生成等价的 Mix 接线。直接插入节点时提供切换提示，避免自动和手动各应用一次。接收节点只访问已经合成的通道，单个投射器的 UV、属性和排序归投射阶段处理。

| 目的 | 在哪里接线 | 结果 |
|---|---|---|
| 光滑箭头 | 贴花的图像 Alpha 接 Principled Alpha，Normal 留空，开启法向写入 | 完全覆盖处使用表面参考法线，箭头外保留底材凹凸 |
| 贴纸保留原纹理 | 贴花关闭法向写入 | 保留下面所有层的法线，无需读取底材 |
| 只保留 35% 的原凹凸 | 贴花 `Normalize(Mix(Surface Normal, 原始底材.Normal, 0.35)) → Principled.Normal` | 仅减弱凹凸，图案颜色仍完整。真实法线强度按单位向量插值解释 |
| 金属面才出现标记 | 贴花 `图像 Alpha × Greater Than(原始底材.Metallic, 0.5) → Alpha` | 同一张贴花横跨金属和混凝土，只覆盖金属区。读取金属度和写入金属度相互独立 |
| 湿迹跟随原粗糙度 | 贴花只写粗糙度，`原始底材.Roughness × 0.25 → Roughness` | 原粗糙度 0.8 在全覆盖处变为 0.2，半覆盖处变为 0.5 |
| 地面统一吸色 | 接收侧 Custom，`Mix(原颜色, 原颜色 × Layers.Value, Layers.Coverage) → Base Color` | 地面可用自己的 UV、顶点色、属性和节点控制所有贴花，无需预先导出底材 |
| 发光指示线 | 贴花只写发光，颜色接 Emission Color，强度设 8，遮罩接 Alpha | 保留底色与高光，亮度随遮罩变化。接收侧需要保留原发光并相加时用 `原发光 + Layers.Value × Layers.Coverage`，接 Emission Color 并设强度 1 |

### 底材读取的时序和取舍

当前管线先提交投射器，再提交接收面的 GBuffer 材质。深度预通道已有可见位置和插值法线，接收材质的纹理、凹凸和金属度还等待执行。单独加一个节点无法取得这些数值。GBuffer 中的漫反射和反射闭包已经经过能量分配与压缩，难以准确反解 Principled 输入。[实际提交顺序](../../source/blender/draw/engines/eevee/eevee_pipeline.cc) · [预通道法线](../../source/blender/draw/engines/eevee/shaders/eevee_surf_depth.bsl.hh) · [闭包编码](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_write.bsl.hh)

```mermaid
flowchart TD
  Z[深度和参考法线] --> Q{投射图使用原始底材插口？}
  Q -->|否| D[按顺序计算贴花材质并累积各通道]
  Q -->|是| R[对可见接收面求值所需的原始参数]
  R --> S[本视图本采样的只读底材快照]
  S --> D
  D --> A[Automatic 合成或 Custom 接收节点]
  A --> P[接收面 Principled]
  P --> G[标准 GBuffer 和延迟光照]
  P --> E[辐射输出和 Emission 通道]
```

| 方案 | 能处理的需求 | 成本与选择 |
|---|---|---|
| 接收材质读取贴花 | 一种底材统一处理所有投射内容，能访问接收材质自己的任意输入 | 复用现有贴花附件，作为 Custom。只看得到排序后的结果，跨材质复用一张自适应贴花仍需投射侧读取 |
| 按需导出原始底材 | 让贴花自己读取颜色、金属度、粗糙度、带凹凸法线与发光 | 推荐作为 Decal Info 的底材数据源。付出额外接收面求值和纹理带宽，所有贴花共享一次导出 |
| 逐层读取上一张贴花的结果 | 例如第二层锈蚀根据第一层油漆修改后的金属度反应 | 需要有序读写隔离、额外批次或按像素逐层执行材质，成本随重叠深度上升。首轮选用稳定的原始底材语义 |

**重叠约定。** 例如金属上先喷非金属底漆，再投射只对金属生效的箭头，箭头仍能读到原金属。关闭写入可透出下层贴花，写回原始底材会覆盖下层贴花。排序只改变合成顺序。每个通道独立保存预乘和 `S` 与覆盖率 `W`。接收节点输出 `S / W` 与 `W`，`W = 0` 时给安全空值，自动合成用 `S + (1-W) × R`。法线保留加权向量长度，到最终混合后再归一化。两层半覆盖的贡献依次为上层 50%、下层 25%、原材质 25%。

**导出范围。** 基于编译后的有效连线统计需要读的参数，与对象写入掩码分开。同步阶段汇总实际提交的投射器需求，处理隐藏原型、可见 GN 实例以及接收网格先于投射器同步的顺序。原型先用同一视图深度相等测试和相同可见性条件，之后用读取型投射盒的屏幕范围限制工作。每视图、每采样重建，主视图与 F12 共用相机抖动、法线朝向、实例属性和时间。导出后切换为只读，再开始投射。禁止每张贴花复制整屏，投射结束即可释放快照。

**明确数据来源。** Automatic 从唯一可识别的接收 Principled 输入图导出参数，裁掉无关计算和 AOV 副作用。Custom 用同一接收图求值，在快照变体中将 Decal Layers 的 Coverage 置零并给 Value 安全空值。用节点接管时生成的接线必须在零覆盖时还原底材。这也给手写图定义了原值。若依赖当前场景着色、多个 BSDF 或无法确定原值，标记 `Valid = 0`。使用底材的贴花默认在该像素跳过并提示原因。连接 Valid 时允许作者显式指定回退，例如用 Switch 或 Mix 选择固定颜色。独立投射照常工作。快照只读取本帧接收图的原始输入。

### 法线、发光与节点兼容

- **法线替换。** 首版把 `Ndecal - Nref` 加到接收着色法线上，留空时扰动为零。新建贴花改为写入世界空间目标法线 `Ndecal` 和独立覆盖率。未连线、平法线图或 Normal Map 强度为零时，目标取 `Nref`。全覆盖消除底材着色凹凸，保留实际几何起伏、曲面插值法线和投影轮廓。部分覆盖执行 `normalize(Sn + (1-Wn) × Nbase)`，对零长度、镜像、掠射角和几何法线半球做保护。要在底材上继续叠细节，可把原始底材法线接入 Bump 的 Normal。法线图按投影 UV 建基底，只处理一次负缩放。[投射写入](../../source/blender/draw/engines/eevee/shaders/eevee_surf_decal.bsl.hh) · [接收合成](../../source/blender/draw/engines/eevee/shaders/eevee_nodetree_lib.bsl.hh)
- **自发光替换。** 贴花提取 `Emission Color × Emission Strength`，按独立覆盖率累积线性 HDR。全覆盖且强度为零时可遮住下层发光。关闭写入则保留下层发光。接收端在 Principled 发光求值前合成一次，沿用标准材质的能量权重、Combined 与 Emission pass。加法通过接收节点显式构造。发光外观、合成器 Glare 和照亮其他几何体属于不同效果，本阶段验收前者。[Principled](../../source/blender/gpu/shaders/material/gpu_shader_material_principled.bsl.hh) · [发光求值](../../source/blender/gpu/shaders/material/gpu_shader_material_open_pbr_util.bsl.hh) · [输出](../../source/blender/draw/engines/eevee/shaders/eevee_surf_deferred.bsl.hh)
- **输出解析。** 当前投射和自动接收分别检查 Surface 的直接上游类型，位置直接接输出会跳过整个投射。共享一套有效输出分析，顺着重定向、静音旁路和节点组找到唯一 Principled。投射器的独立 Emission 节点、数值、向量或颜色直连 Surface 时，按 Blender 的隐式发光约定输出发光预览，只写发光，UI 明示所需写入通道和覆盖范围。断开 Principled 后原 Alpha 遮罩也随之脱离有效图。若要保留箭头形状，把归一化后的 Position 接回 Principled 的发光颜色并保留 Alpha。对难以还原为一组参数的 Mix/Add Shader、循环、编译失败显示材质名、具体节点和修正建议。[输出检查](../../source/blender/draw/engines/eevee/eevee_decal.cc) · [隐式发光转换](../../source/blender/nodes/shader/node_shader_tree.cc)
- **坐标和属性。** 图像纹理 Vector 留空、Texture Coordinate 的 UV、未指定名称的 UV Map 与 Decal Info 的 UV 统一为平面投射。Generated 保持盒内三维坐标，三维噪波可显式接 UV 得到平面纹理。当前通用几何属性分支把大量属性填成 UV，需仅给合法 UV 请求传入 UV。命名网格 UV、顶点属性、Pointiness、Random Per Island 等缺少来源时提供诊断。Geometry 的 Position 可用于命中点，Normal 和 True Normal 当前共用参考法线，Backfacing 反映投射图元。需要真实底材属性时在接收图读取。[属性生成](../../source/blender/draw/engines/eevee/eevee_shader.cc) · [Geometry](../../source/blender/gpu/shaders/material/gpu_shader_material_geometry.bsl.hh)
- **覆盖率。** `Alpha × Opacity × Edge × Angle × Screen` 只施加一次。Opacity 表示整体混合强度。Edge Fade 按最近盒面距离平滑淡出，包括投射深度两端。Angle Fade 用 `dot(Nref, -Direction)` 的余弦阈值，背面始终剔除。Screen Fade 取裁屏前投影盒宽占屏宽、高占屏高中的较大值 `s`，权重为 `smoothstep(0, 阈值, s)`，阈值 1 且 `s=0.5` 时权重 0.5。三项设为 0 分别关闭对应淡出。UI 用“边界宽度、掠射角余弦、屏幕占比阈值”说明单位。独立通道遮罩可在后续为贴花输出增加可选权重，直接相乘到对应通道的覆盖率。[投射范围](../../source/blender/draw/engines/eevee/shaders/eevee_geom_decal.bsl.hh) · [淡出计算](../../source/blender/draw/engines/eevee/shaders/eevee_surf_decal.bsl.hh)

### 精度、资源和文件兼容

在现有四层 RGBA8 与一层 RGBA16F 基础上增加一个 RGBA16F 发光目标，五通道 24 B/像素，六通道 32 B/像素。每张发光贴花都可与非发光层重叠，零强度也能写覆盖。资源裁剪需依据有效写入、接收需求和可证明的零贡献，单看强度会漏掉遮挡。优先复用相同格式纹理数组的层视图。同步检查附件布局、管线预编译格式、采样器预留和缓存键。将现有写死的五位 `31` 掩码改为统一通道定义，分别记录接收策略、自动写入和节点采样需求。[附件](../../source/blender/draw/engines/eevee/eevee_decal.cc) · [编译与管线布局](../../source/blender/draw/engines/eevee/eevee_shader.cc) · [纹理槽位](../../source/blender/draw/engines/eevee/eevee_defines.hh)

原始底材快照先用一个 RGBA8 存粗糙度、金属度、高光级别和有效位，基础色、带凹凸法线和发光各用一个按需 RGBA16F。只读标量组额外 4 B/像素，所有组为 28 B/像素。按 1080p / 4K UHD 单份估算，全部六通道约 63.28 / 253.13 MiB，完整快照另加 55.37 / 221.48 MiB。贴花覆盖与完整快照并存为 118.65 / 474.61 MiB，另计原本未启用的预通道法线、对齐和纹理池。只读局部会减少求值量，全屏纹理的分配量仍按分辨率算。RGBA8 基础色写入保持首版 LDR 限制，HDR 自发光独立验证。后续支持 IOR、高光染色、Coat、Sheen 时按实际精度和闭包预算评估分组，优先开放接收侧通过遮罩驱动这些插口。

新建对象使用全选和法线替换。旧文件中的写入与接收选择按保存值恢复，已有发光写入位缺省为关。已有法向写入的项目可使用“叠加细节”模式保留旧外观，用户可在对象上显式切换为“替换”。在开发分支旧文件与目标版本间优先用新字段的 DNA 存在性判定迁移，使用文件副本验证回退。

**混用两种法线行为时的验证重点。** 维持首版的扰动层累积，另存新替换层权重 `Wr`。每层均写 `a × (Ndecal - Nref)` 和法向覆盖率，替换层另写 `a` 到 `Wr`，细节层让 `Wr` 透传。最终向量为 `总扰动 + Wr × Nref + (1-Wr) × Nbase`。这样全为旧层时保留原公式，全为替换层时等价于标准法线覆盖。若细节位于替换上方，上层扰动仍会按其覆盖率衰减下层扰动，因此需用图像对照评估。Custom 需要能复现同一公式，法向通道额外提供扰动和替换权重。单一模式直接使用已有覆盖率或常量，混用时额外存储的权重单列预算。

## UE 的原理和操作

UE 的 DBuffer 表达式在接收材质中读贴花，手动应用时需关掉自动响应以避免重复混合。UE 的发光和 AO 走额外绘制。Unity URP 提供 Normal Alpha、MAOS Alpha 和 Affect Emission，Godot 的 Albedo Mix 允许去掉颜色并保留法向及 ORM 效果。这里沿用接收侧可编程混合和通道独立控制，再按需求给投射材质增加原始底材读取。[Epic · Decal Materials](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-materials-in-unreal-engine) · [Unity · URP Decal](https://docs.unity3d.com/6000.0/Documentation/Manual/urp/prebuilt-shader-graphs-urp-decal.html) · [Godot · Using Decals](https://docs.godotengine.org/en/stable/tutorials/3d/using_decals.html)

投射盒限定覆盖范围。渲染器从屏幕深度找到可见表面，把表面位置变换到投射器局部空间，得到盒内遮罩与贴图坐标。UE5 默认的 DBuffer 路径在 Base Pass 前累积颜色、法线和粗糙度组，接收材质在 Base Pass 中读取并应用。粗糙度组还涉及 Metallic 和 Specular。另一条 GBuffer 路径在 Base Pass 后、光照前混合材质数据。引擎按平台和渲染配置选择路径。Emissive 和 AO 有额外的渲染处理。[Epic · Decal Materials](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-materials-in-unreal-engine)

1. 新建材质，将 `Material Domain` 设为 `Deferred Decal`，选择 `Translucent` 或 `Alpha Composite`，连接颜色、法线、粗糙度等贴图及 `Opacity`。
2. 把材质拖进场景，或赋给 `Decal Actor`。旋转箭头朝向目标，调宽高覆盖图案，缩短投射深度以减少投到相邻表面的情况。
3. 用 `Sort Order` 处理重叠，高值显示在上层。用 `Fade Screen Size` 控制远距离淡出。接收组件的 `Receives Decals` 控制整件物体的接收资格，接收材质的 `Decal Response` 控制 DBuffer 通道响应。[Epic · Decal Actors](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-actors-in-unreal-engine) · [Epic · Decal Response](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-materials-in-unreal-engine)

## 首版 Blender 用户流程

### 手动摆放

1. 使用 EEVEE，在接收网格上给一个不透明的 `Principled BSDF` 材质，将 BSDF 直接接到 `Material Output > Surface`。切到 `Rendered` 视图。
2. 用 `Shift+A > Empty > Decal` 创建贴花。让投射盒与接收面相交，箭头沿局部 `-Z` 指向表面。`X/Y` 对应 U/V。面吸附时让局部 `+Z` 对齐表面法线。
3. 选中贴花，在数据属性的 `Empty` 面板点 `New` 或选择 Surface 材质。在 Shader Editor 里把 `Image Texture` 的 `Vector` 留空，自动使用每个投射盒的 UV。颜色接 Principled 的 `Base Color`，遮罩接 `Alpha`，BSDF 直接接 `Material Output > Surface`。有透明背景的图像可直接使用纹理的 `Alpha` 输出。
4. 用 `Size` 设置宽、高、深，用 `Opacity` 乘材质 Alpha。`Write` 默认只开 Base Color，可独立开启 Roughness、Metallic、Normal 和 Specular IOR Level。勾选的通道会写入常量零、纯黑或未连线的默认值。
5. 用 `G/R/S` 调整盒体。`Sort Order` 较高的贴花覆盖较低的贴花。`Edge Fade`、`Angle Fade`、`Screen Fade` 分别控制盒边、掠射角和小尺寸淡出。
6. 接收网格的 `Object Properties > Visibility > Receives Decals` 控制整个对象。`Material Properties > Settings > Surface > Decal Response` 逐通道控制该材质。Outliner 的 `Decals` 和 `Empties` 可以分别筛选列表，眼睛和相机图标分别控制视口和最终渲染的可见性。

| 制作目的 | 勾选通道 | 材质接线 | 预期结果 |
|---|---|---|---|
| 雨后湿迹 | Roughness | 灰度水迹遮罩接 Alpha，Principled Roughness 设为 0.08 | 路面原色与凹凸仍可见，高光随湿迹收紧 |
| 细划痕 | Normal | 非颜色纹理经 `Normal Map · Tangent Space` 接 Normal，强度由属性驱动 | 划痕跟随投射盒旋转，原表面的凹凸仍可见 |
| 金属上的喷漆 | Base Color、Metallic，按需加 Roughness | 图案颜色乘实例色，Alpha 乘实例不透明度，Metallic 设为 0 | 完全覆盖处变为介质，露出的底材仍呈金属反射 |

法线贴图设为 `Non-Color`，接入 `Normal Map` 的 `Color`，选择 `Tangent Space`。贴花材质会使用投射盒的 U/V 和预通道法线构造切线基底。

### 几何节点散布与参数驱动

在接收网格或独立散布对象上建立 GN。对原网格使用修改器时，用 `Join Geometry` 同时输出原网格和贴花实例。原型用单位缩放，投射盒较薄，点的局部 `+Z` 沿表面法线。绕局部 Z 随机旋转，XY 缩放调图案大小，Z 缩放调穿透深度。

```text
Distribute Points on Faces ── Points / Rotation ─┐
Object Info (Decal, Original, As Instance) ─────┴→ Instance on Points
  → Store Named Attribute (Instance, Color, decal_tint)
  → Store Named Attribute (Instance, Float, decal_roughness)
  → Store Named Attribute (Instance, Float, coverage)
  → Join Geometry (原网格可选) → Group Output
```

| 参数来源 | 材质节点 | 用法 |
|---|---|---|
| 手摆对象的自定义属性 | `Attribute · Object` | 从当前贴花对象读取。实例使用原型对象的属性，适合一批贴花共用设置。 |
| GN 实例域或手摆对象 | `Attribute · Instancer` | GN 实例域由内向外查找，再查散布宿主、原型对象。手摆对象可直接读自身属性，便于共用节点树。 |
| 每实例变化 | `Color`、`Fac`、`Vector` 输出 | `decal_tint` 乘底色，`decal_roughness` 接 Roughness，`coverage` 乘贴图 Alpha，`decal_uv_offset` 经 Vector Math 偏移 UV。 |

属性名称可由用户自定，写入端与 Attribute 节点名称一致即可。建议示例原型提供白色 `decal_tint`、`coverage = 1`、`decal_roughness = 0.5` 和零向量偏移。查找失败沿用 Attribute 节点的缺失值语义，当前对象属性查找函数返回零向量。`decal_opacity` 也是投射对象的 RNA 属性名，若将同一个 0.5 再接进 Alpha，叠加对象 Opacity 后得到 0.25。解析与上传复用 [ObjectRef](../../source/blender/draw/intern/draw_handle.hh)、[实例属性查找](../../source/blender/blenkernel/intern/object_dupli.cc) 和 [Draw Manager](../../source/blender/draw/intern/draw_manager.cc)。

**保留贴花对象引用。** 可以关闭原型的眼睛和相机图标，保留散布宿主可见。`Object Info` 必须勾选 `As Instance`。`Realize Instances` 会移除 Empty 的投射器引用，需在其他几何分支完成实体化，再与贴花实例合并。[实例属性及实体化测试](../../tests/python/npr/decal/test_render.py)

## 首版范围

| 项目 | 计划范围 | 验收重点 |
|---|---|---|
| 对象与材质 | Decal Empty，单个共享 Surface Material，普通属性和 Shader Editor | 复制、撤销、链接、保存重开，材质与对象属性独立编辑 |
| 接收面 | 主视图中不透明、单一标准 Principled 的延迟网格材质 | 对象 `Receives Decals` 和材质 `Decal Response` 分别控制整体与通道资格，同一网格可混用受支持和其他材质 |
| 核心通道 | Alpha 覆盖率，Base Color、Roughness、Metallic、Normal、Specular IOR Level 独立写入 | 三种示例可组合，支持写零值、按顺序覆盖、保留底层细节 |
| 投射控制 | 盒体变换、排序、边缘/角度/屏幕淡出 | 透视、正交、相机入盒、近裁面、背侧、负缩放 |
| 程序化 | 保持实例的 GN 散布，Float、Color、Vector，隐藏原型 | 共用材质时逐实例有差异，更新、动画和重开稳定 |
| 接收限制 | 首版要求直连 Principled，透明、SSS、折射、NPR、探针、细分着色路径均有资格限制 | 现有编译标志可能将即便数值恒为 1 的 Alpha 连线归入透明，需验证可证明恒为 1 的情况与真实透明的差异 |
| 后续范围 | IOR、高光染色、Coat、Sheen 的独立投射，多个混合闭包、AO、网格贴花、Cycles、探针与烘焙 | 当前贴花写入的是高光 IOR 级别，普通 IOR 是另一个参数。涂层等接收面自身属性可继续参与标准着色 |

## 数据和编辑器设计

**对象与通道资格。** 在 `OB_EMPTY` 的 `empty_drawtype` 增加 `OB_EMPTY_DECAL`，以统一的对象判定供 UI、实例化与 EEVEE 共用。现有 Empty 的选择、层级、驱动和实例化可直接复用。`BKE_object_material_count_eval` 对 Empty 返回 0，因此用单个 `Object.decal_material` 持有 Material ID。对象持有 `Write Channels` 位掩码、覆盖率、排序和淡出。接收网格有 `receives_decals` 开关，普通 Surface Material 再提供 `Decal Response` 位掩码，可逐材质选择颜色、粗糙度、金属度和法线是否接受覆盖。普通材质槽 API 沿用现有语义。尺寸采用局部全宽、全高、全深，对象矩阵只施加一次。叠加层、拾取、裁剪和 shader 共享同一盒体定义。[Empty 枚举](../../source/blender/makesdna/DNA_object_types.h) · [材质访问](../../source/blender/blenkernel/intern/material.cc) · [Empty Overlay](../../source/blender/draw/engines/overlay/overlay_empty.hh)

**生命周期。** 让 `object.cc` 的 ID 遍历、依赖图关系、RNA 赋值与更新、复制、remap、撤销、链接和保存重开都能跟踪该引用。切换为普通显示类型时保留引用并停用投射，切回时恢复。Image 数据或集合实例占用中的 Empty 需先显式解除对应用途。选中贴花时，属性编辑器与 Shader Editor 从同一对象引用取得材质。[对象 ID](../../source/blender/blenkernel/intern/object.cc) · [属性上下文](../../source/blender/editors/space_buttons/buttons_context.cc) · [着色节点上下文](../../source/blender/nodes/shader/node_shader_tree.cc) · [节点编辑器](../../scripts/startup/bl_ui/space_node.py)

**快速筛选。** 在 `SO_FILTER_OB_TYPE` 聚合中加入独立过滤位，先识别贴花变体，再处理普通 Empty。同步 RNA、Outliner 类型面板和行图标。GN 副本在实例域管理，Outliner 呈现场景中的原型和宿主。[过滤枚举](../../source/blender/makesdna/DNA_space_enums.h) · [RNA](../../source/blender/makesrna/intern/rna_space.cc) · [树过滤](../../source/blender/editors/space_outliner/outliner_tree.cc) · [Outliner UI](../../scripts/startup/bl_ui/space_outliner.py)

**同步。** `Instance::object_sync` 为 Decal 变体提供专属分派，复用 `ObjectRef` 的评估矩阵、实例索引、可见性和属性请求。GN 的 `ensure_geometry_instances()` 为贴花保留对象引用。依赖图更新时同步材质、变换和实例属性变化。[EEVEE 对象分派](../../source/blender/draw/engines/eevee/eevee_instance.cc) · [Object Info](../../source/blender/nodes/geometry/nodes/node_geo_object_info.cc) · [实例引用转换](../../source/blender/blenkernel/intern/geometry_set_instances.cc)

## 渲染方案评估

EEVEE 将 Principled 输入计算成漫反射、高光等光照闭包，再紧凑编码进 GBuffer。Base Color 和 Metallic 的原始值很难从闭包反解。`GBUFFER_LAYER_MAX` 为 3，逻辑 bin 还规定闭包用途，与实际压紧后的物理层有区别。普通介质常用漫反射和反射两层，纯金属常用一层，Coat 可能占第三层。`sd.emission` 走辐射值和 Emission pass。[GBuffer 类型](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_types.bsl.hh) · [写入](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_write.bsl.hh) · [读取](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_read.bsl.hh) · [延迟表面](../../source/blender/draw/engines/eevee/shaders/eevee_surf_deferred.bsl.hh)

| 路线 | 合成方式 | 适用条件与代价 |
|---|---|---|
| A · 写后合并闭包 | 对相容的漫反射和高光闭包分别混色，合并为单一粗糙度和法线，再编码 | 适合严格要求在 GBuffer 写完后合成的项目。Base Color、Metallic 只能近似，高光能量和形状有偏差，还要处理量化与重分类。 |
| B · 写后追加闭包 | 按 `(1-a) × 接收 BRDF + a × 贴花 BRDF` 保留两套高光和法线 | 两份普通半覆盖材质常需 `2 + 2 = 4` 层，已超过现有上限。扩层牵涉分类、光照和反射成本，重叠贴花继续增加压力。 |
| C · 写前累积输入，首版采用 | 按通道累积贴花，在接收 Principled 输入端合成，复用标准闭包生成与 GBuffer 写入 | 能逐通道修改湿迹、划痕和喷漆。需要额外屏幕附件、材质编译变体和可识别的 Principled 输入。 |

```mermaid
flowchart TD
  Z[主视图深度预通道] --> T[路线 C · 累积贴花通道]
  T --> P[混合接收面的 Principled 输入]
  P --> G[标准 GBuffer 写入]
  G --> S[StencilClassify]
  Z --> B[路线 A 或 B · 先写标准 GBuffer]
  B --> M[合并或追加贴花闭包]
  M --> S
  S --> L[延迟光照和反射]
```

导出完整接收面参数再重建闭包需要额外保存颜色、金属度、粗糙度、法线、IOR、高光强度与染色、多散射选项等信息，并再次求值。C 只缓存贴花贡献，接收材质保留自己的其他输入。

### 首版投射和通道合成

1. **投射。** 先做视锥和屏幕包围矩形裁剪。用当前采样的深度和逆视投影矩阵恢复世界位置 `P`。设 `M` 为贴花实例矩阵，`size` 为正的局部全尺寸，`q = (inverse(M) × vec4(P, 1)).xyz / size`。各轴 `abs(q) ≤ 0.5` 时 `UV = q.xy + 0.5`。跳过背景、奇异变换及盒外像素。相机在盒内或跨近裁面时仍须覆盖有效区域，每实例每像素只累积一次。盒体仅限定投影，深度和阴影由接收几何提供。
2. **覆盖。** `D` 为变换后的单位投射方向。以 `dot(Nref, -D)` 排除背侧并做角度平滑衰减。盒边按局部边界距离、屏幕淡出按投影视图占比计算。`a = saturate(Alpha × 对象不透明度 × 边界权重 × 角度权重 × 屏幕权重)`。Alpha 只参与一次覆盖计算，贴花编译变体绕开普通透明抖动与已预乘闭包的重复加权。
3. **排序。** `Sort Order` 从低到高，平级按原型和宿主的会话 ID 及实例持久路径排序。需要跨文件重开保持严格顺序时，为重叠原型指定不同排序值。排序后，材质、通道、大小和衰减参数相同且资源索引连续的相邻记录可合并绘制。
4. **独立通道。** C 中每个启用的通道有预乘值 `S` 和权重 `W`，初值都为 0。每次写入 `S' = a × v + (1-a) × S`、`W' = a + (1-a) × W`。接收值 `R` 的合成结果为 `S + (1-W) × R`。关闭通道相当于该通道的 `a = 0`。颜色在线性空间合成，Metallic 和感知 Roughness 分别混合。两层半透明同通道的预期值是 `0.5 × 上层 + 0.25 × 下层 + 0.25 × 底材`。
5. **法线。** 将投影 U 轴投到 `Nref` 的切平面并正交化，用投影 V 轴选择副切线符号。累积世界空间扰动 `Ndecal - Nref`，将加权扰动加到接收材质的着色法线上，归一化并检查几何法线半球。平坦贴图和零强度对应零扰动。底材已有强凹凸时，叠加采用近似算法。[Normal Map](../../source/blender/gpu/shaders/material/gpu_shader_material_normal_map.bsl.hh)

### EEVEE 接入约束

- **材质编译。** `MAT_PIPE_DECAL` 复用普通 Surface 材质，从直连 Material Output 的 Principled 提取贴花参数。投射坐标来自贴花实例，写入通道由对象保存。缓存键区分常规材质、贴花参数求值和接收材质变体。[编译入口](../../source/blender/draw/engines/eevee/eevee_shader.cc) · [Principled BSL](../../source/blender/gpu/shaders/material/gpu_shader_material_principled.bsl.hh)
- **闭包上界。** 静态 `Metallic = 1` 可令编译器裁去 Diffuse。可接收变体须考虑贴花使介质与金属互换、反射变彩色的可能，校正材质标志、`to_gbuffer_bin_count` 和层数。只给有此需要的材质与视图增加成本。另测画面中只有纯金属接收面时的分配。[Principled 编译标志](../../source/blender/nodes/shader/nodes/node_shader_bsdf_principled.cc) · [闭包计数](../../source/blender/draw/engines/eevee/eevee_material.hh)
- **接收资格。** C 在接收表面求值时检查当前对象和材质资格。实例化网格按其原型对象开关处理。预通道法线按需分配，可能只有 `1×1`，启用投射角和法线时同步申请、绑定并检查写入。`object_id_tx` 依赖 raycast，只有 16 位且有 stencil 复用。A/B 应从接收表面显式输出资格掩码。[资源分配](../../source/blender/draw/engines/eevee/eevee_renderbuffers.cc) · [视图绑定](../../source/blender/draw/engines/eevee/eevee_view.cc) · [深度预通道](../../source/blender/draw/engines/eevee/shaders/eevee_surf_depth.bsl.hh)
- **时序和同步。** `StencilClassify` 已在 `gbuffer_ps_` 尾部，提交后紧接光照和硬件光追消费者。A/B 需把合成放在分类前，或在写后重做分类并保留用户 stencil。显式处理附件读写依赖、对象标识、NPR payload 及反射输入。C 在预通道后写独立附件，切换为只读后再供接收材质采样。[延迟管线](../../source/blender/draw/engines/eevee/eevee_pipeline.cc)

### 资源预算

按单视图单份未压缩纹理估算，`MiB = 宽 × 高 × 每像素字节 / 2²⁰`。每行是独立增量或备选布局。实际峰值还取决于附件寿命、对齐、纹理池复用、闭包上界和后端。默认双 bin GBuffer 的示例按两层 4 B header、每 bin 两层 4 B 闭包数据和一层 4 B 法线计算。[层数](../../source/blender/draw/engines/eevee/eevee_pipeline.hh) · [纹理格式](../../source/blender/draw/engines/eevee/eevee_gbuffer.hh)

| 用途 | B/像素 | 1920×1080 | 3840×2160 |
|---|---:|---:|---:|
| 首版五通道，颜色、粗糙度、金属度、高光各占一层 RGBA8，法线扰动 RGBA16F | 24 | 47.46 MiB | 189.84 MiB |
| 额外预通道法线，视图原先未启用时 | 4 | 7.91 MiB | 31.64 MiB |
| 材质层提案的发光 RGBA16F 增量 | 8 | 15.82 MiB | 63.28 MiB |
| A/B 若需完整双 bin GBuffer 副本 | 32 | 63.28 MiB | 253.13 MiB |
| 额外一个闭包 bin 的数据和法线 | 12 | 23.73 MiB | 94.92 MiB |

RGBA8 颜色按线性 LDR 存储。依赖图中没有带材质的投射器时释放贴花纹理。存在原型但没有投射提交时使用 `1×1` 占位纹理。有投射提交时按视图尺寸分配，顶点着色器将每个投射盒的覆盖矩形裁到屏幕内。上述预算按纹理格式计算，实测峰值需计入其他渲染资源。

## 材质层提案的开发阶段和通过条件

每阶段形成独立可回滚变更。可单测的投影、排序、属性和 ID 生命周期先建立失败用例。GPU 工作先固定相机、灯光、采样、色彩管理和无贴花参考图，按线性数据读回比较。

| 阶段 | 开发内容 | 通过条件 |
|---|---|---|
| 0 · 验证底材读取 | 在 Vulkan 用一张遮罩跨越粗糙度不同的两个材质槽，导出同采样的粗糙度和带 Bump 的世界法线。手工接线作参考图 | 粗糙度 0.8 按 0.25 倍写回得到 0.2，半覆盖得到 0.5。镜头和对象移动时边界一致，带两层贴花仍读到原值。断开最后一个读取插口后，底材导出工作量归零 |
| 1 · 法线与编辑体验 | 新建默认值、旧文件迁移、C 号图标、投射箭头、写入快捷设置、接收面板和淡出提示 | 噪波地面加箭头，Normal pass 对照平滑、关闭、平法线图、旧扰动、两种顺序叠放、镜像和旋转 90°。检查缩放、薄盒、复制、撤销、保存重开、Outliner 独立过滤 |
| 2 · 六通道与图解析 | 接入 HDR 发光、通道标志、管线格式和材质缓存。统一解析投射与自动接收的重定向、组和输出诊断 | 无灯测试发光强度 8 和半覆盖 4，黑色覆盖下层发光，关闭发光写入保留下层。对照 Combined 与 Emission。Position 直连有预览，错误图有提示。覆盖金属变介质、Alpha 常量连线和真实透明 |
| 3 · 投射节点 | 接入 Decal Info、坐标与缺失属性诊断，完成按使用情况导出的底材参数及 Valid | 跨材质槽金属遮罩、原凹凸保留 35%、未命名 UV、虚构 UV 名、空属性与任意 GN 属性均有对照。切换视图、覆盖遮挡、相机入盒、无效底材时结果可复现 |
| 4 · 接收节点 | 接入 Decal Layers 和接收策略。让接收图编译器将附件采样需求与自动应用分别处理 | 节点接管前后画面一致，半覆盖只应用一次，0/1 覆盖与无贴花通过。重叠异通道时各权重独立。自定义吸色、发光相加、对象禁用与材质 Off 均通过。与底材快照组合时无递归 |
| 5 · 性能与回归 | 在 1080p 和 4K 记录 0、100、1,000、3,000 实例的 CPU 同步、GPU 时间与显存峰值。分开测普通投射、只读标量、全量读取和高重叠 | 无读需求时跳过快照。固定采样核对 Vulkan 视口和 F12，复查普通材质、GBuffer、GN 及旧文件。用可用第二后端验证附件和采样限制 |

后台运行对象与渲染用例，视口用例在带窗口的隔离会话内运行。网格散布测试逐点核对 3,000 个实例的颜色与透明度。性能评估需另行记录帧时间、覆盖率和显存峰值。[对象及保存重开](../../tests/python/npr/decal/test_object.py) · [渲染与散布](../../tests/python/npr/decal/test_render.py) · [视口刷新](../../tests/python/npr/decal/test_viewport.py) · [GBuffer 回归](../../tests/python/npr/test_gbuffer_output.py)
