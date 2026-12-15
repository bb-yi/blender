# EEVEE 投射贴花系统开发计划

## 首版建议

用 `Empty > Decal` 表示一个带方向的投射盒。每个贴花对象引用一份普通 Surface 材质，多个对象和几何节点实例可以共用它。美术通过 Principled BSDF、贴图和 Attribute 节点制作外观，通过贴花对象指定写入通道、投射范围和叠放顺序。首版面向 EEVEE 主视图和 F12 的不透明 PBR 表面。

建议优先验证 **路线 C，先累积贴花通道，由接收面的标准 Principled 写 GBuffer**。一张湿迹只改粗糙度，一条划痕只扰动法线，一层油漆能把裸金属覆盖为非金属。三者可叠在同一个物体上，接收面继续使用现有延迟光照与反射。路线选择取决于阶段 0 的图像、材质编译和显存验证。

## UE 的原理和操作

投射盒限定覆盖范围。渲染器从屏幕深度找到可见表面，把表面位置变换到投射器局部空间，得到盒内遮罩与贴图坐标。UE5 默认的 DBuffer 路径在 Base Pass 前累积颜色、法线和粗糙度组，接收材质在 Base Pass 中读取并应用。粗糙度组还涉及 Metallic 和 Specular。另一条 GBuffer 路径在 Base Pass 后、光照前混合材质数据。引擎按平台和渲染配置选择路径。Emissive 和 AO 有额外的渲染处理。[Epic · Decal Materials](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-materials-in-unreal-engine)

1. 新建材质，将 `Material Domain` 设为 `Deferred Decal`，选择 `Translucent` 或 `Alpha Composite`，连接颜色、法线、粗糙度等贴图及 `Opacity`。
2. 把材质拖进场景，或赋给 `Decal Actor`。旋转箭头朝向目标，调宽高覆盖图案，缩短投射深度以减少投到相邻表面的情况。
3. 用 `Sort Order` 处理重叠，高值显示在上层。用 `Fade Screen Size` 控制远距离淡出。接收组件的 `Receives Decals` 控制整件物体的接收资格，接收材质的 `Decal Response` 控制 DBuffer 通道响应。[Epic · Decal Actors](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-actors-in-unreal-engine) · [Epic · Decal Response](https://dev.epicgames.com/documentation/en-us/unreal-engine/decal-materials-in-unreal-engine)

## Blender 用户流程

### 手动摆放

1. `Shift+A > Empty > Decal` 创建贴花。视口显示方向箭头、盒体和贴图上边标记。沿局部 `-Z` 投射，`X/Y` 对应 U/V。启用面吸附并让局部 `+Z` 对齐表面法线，贴花中心落在接收面上。
2. 选中贴花，在材质属性中点 `New` 或选择已有 Surface 材质。Shader Editor 直接显示这份材质。用 `Texture Coordinate · Object`，对象字段选当前 Decal Empty，坐标经 Mapping 后接图像纹理。启用 `From Instancer` 时，GN 实例使用原型变换。颜色接 Principled `Base Color`，遮罩接 `Alpha`，BSDF 接 `Material Output · Surface`。
3. 在对象的 `Decal` 面板设置宽、高、深、整体不透明度和 `Write Channels`。建议新对象默认只写 Base Color。按需打开 Roughness、Metallic、Normal。勾选决定是否写入，Principled 输入节点常量 `0`、纯黑和未连线的默认值都能作为有效值。
4. 用 `G/R/S` 调整盒体，用 `Sort Order`、盒边淡出、角度淡出和屏幕尺寸淡出调整边界。盒边和角度淡出是 Blender 侧的操作设计。接收网格的 `Receives Decals` 默认开启，可单独关闭。
5. 在 Outliner 用独立图标和 `Show Decals` 筛选贴花。只保留该类即可集中选择、移动或批量编辑。`Show Empties` 管理其余 Empty，眼睛和相机图标沿用视口及最终渲染可见性。

| 制作目的 | 勾选通道 | 材质接线 | 预期结果 |
|---|---|---|---|
| 雨后湿迹 | Roughness | 灰度水迹遮罩接 Alpha，Principled Roughness 设为 0.08 | 路面原色与凹凸仍可见，高光随湿迹收紧 |
| 细划痕 | Normal | 非颜色纹理经 `Normal Map · Tangent Space` 接 Normal，强度由属性驱动 | 划痕跟随投射盒旋转，原表面的凹凸仍可见 |
| 金属上的喷漆 | Base Color、Metallic，按需加 Roughness | 图案颜色乘实例色，Alpha 乘实例不透明度，Metallic 设为 0 | 完全覆盖处变为介质，露出的底材仍呈金属反射 |

投射法线应使用贴花 `U/V` 基底。常规 `Normal Map · Tangent` 依赖接收网格 tangent，不能直接解释 Decal 纹理。材质求值需从投射坐标构造法线变换，再让接收 shading normal 应用扰动。如果现有节点接口不能清晰表达这种空间，增加轻量 `Decal Normal` 变换节点，节点声明数据空间，不增加新材质域。

### 几何节点散布与参数驱动

在接收网格或独立散布对象上建立 GN。对原网格使用修改器时，用 `Join Geometry` 同时输出原网格和贴花实例。原型用单位缩放，投射盒较薄，点的局部 `+Z` 沿表面法线。绕局部 Z 随机旋转，XY 缩放调图案大小，Z 缩放调穿透深度。

```text
Distribute Points on Faces ── Points / Rotation ─┐
Object Info (Decal, Original, As Instance) ─────┴→ Instance on Points
  → Store Named Attribute (Instance, Color, decal_tint)
  → Store Named Attribute (Instance, Float, decal_roughness)
  → Store Named Attribute (Instance, Float, decal_opacity)
  → Join Geometry (原网格可选) → Group Output
```

| 参数来源 | 材质节点 | 用法 |
|---|---|---|
| 手摆对象的自定义属性 | `Attribute · Object` | 从当前贴花对象读取。实例使用原型对象的属性，适合一批贴花共用设置。 |
| GN 实例域或手摆对象 | `Attribute · Instancer` | GN 实例域由内向外查找，再查散布宿主、原型对象。手摆对象可直接读自身属性，便于共用节点树。 |
| 每实例变化 | `Color`、`Fac`、`Vector` 输出 | `decal_tint` 乘底色，`decal_roughness` 接 Roughness，`decal_opacity` 乘贴图 Alpha，`decal_uv_offset` 经 Vector Math 偏移 UV。 |

建议示例原型提供白色 `decal_tint`、`decal_opacity = 1`、`decal_roughness = 0.5` 和零向量偏移。查找失败沿用 Attribute 节点的缺失值语义，当前对象属性查找函数返回零向量。材质模板用显式属性提供默认值。解析与上传复用 [ObjectRef](../../source/blender/draw/intern/draw_handle.hh)、[实例属性查找](../../source/blender/blenkernel/intern/object_dupli.cc) 和 [Draw Manager](../../source/blender/draw/intern/draw_manager.cc)。

**实例链边界**。用普通 Cube Empty 作原型，在三个点上实例化，写一个 Instance 域 Float。Blender 5.3.1 RC `2de4443eab15` 隔离场景的视口依赖图中，原型无数据、材质槽数为 0。`As Instance` 开启时有 3 个实例，分别隐藏原型的眼睛、禁用原型视口显示或启用 `Pick Instance` 时仍有 3 个。接入 `Realize Instances` 或关闭 `As Instance` 后为 0，恢复接线后为 3。首版要求保留对象实例引用。GPU 读值、渲染隐藏与 F12 单独验收。

## 首版范围

| 项目 | 计划范围 | 验收重点 |
|---|---|---|
| 对象与材质 | Decal Empty，单个共享 Surface Material，普通属性和 Shader Editor | 复制、撤销、链接、保存重开，材质与对象属性独立编辑 |
| 接收面 | 主视图中不透明、单一标准 Principled 的延迟网格材质 | 对象 `Receives Decals` 和材质 `Decal Response` 分别控制整体与通道资格，同一网格可混用受支持和其他材质 |
| 核心通道 | Alpha 覆盖率，Base Color、Roughness、Metallic、Normal 独立写入 | 三种示例可组合，支持写零值、按顺序覆盖、保留底层细节 |
| 投射控制 | 盒体变换、排序、边缘/角度/屏幕淡出 | 透视、正交、相机入盒、近裁面、背侧、负缩放 |
| 程序化 | 保持实例的 GN 散布，Float、Color、Vector，隐藏原型 | 共用材质时逐实例有差异，更新、动画和重开稳定 |
| 条件扩展 | Emission 作为独立增量，接收材质逐通道 Response 和 Specular 后续评估 | Emission 需同时通过 Combined 和 Emission pass，单独报告成本 |
| 后续范围 | NPR、Cycles、Coat、SSS、透明、折射、任意混合闭包、AO、网格贴花、探针与烘焙 | 首版对超出范围的贴花材质给出定位提示，对其他接收材质按原路径着色 |

## 数据和编辑器设计

**对象与通道资格。** 在 `OB_EMPTY` 的 `empty_drawtype` 增加 `OB_EMPTY_DECAL`，以统一的对象判定供 UI、实例化与 EEVEE 共用。现有 Empty 的选择、层级、驱动和实例化可直接复用。`BKE_object_material_count_eval` 对 Empty 返回 0，因此用单个 `Object.decal_material` 持有 Material ID。对象持有 `Write Channels` 位掩码、覆盖率、排序和淡出。接收网格有 `receives_decals` 开关，普通 Surface Material 再提供 `Decal Response` 位掩码，可逐材质选择颜色、粗糙度、金属度和法线是否接受覆盖。普通材质槽 API 沿用现有语义。尺寸采用局部全宽、全高、全深，对象矩阵只施加一次。叠加层、拾取、裁剪和 shader 共享同一盒体定义。[Empty 枚举](../../source/blender/makesdna/DNA_object_types.h) · [材质访问](../../source/blender/blenkernel/intern/material.cc) · [Empty Overlay](../../source/blender/draw/engines/overlay/overlay_empty.hh)

**生命周期。** 让 `object.cc` 的 ID 遍历、依赖图关系、RNA 赋值与更新、复制、remap、撤销、链接和保存重开都能跟踪该引用。切换为普通显示类型时保留引用并停用投射，切回时恢复。Image 数据或集合实例占用中的 Empty 需先显式解除对应用途。选中贴花时，属性编辑器与 Shader Editor 从同一对象引用取得材质。[对象 ID](../../source/blender/blenkernel/intern/object.cc) · [属性上下文](../../source/blender/editors/space_buttons/buttons_context.cc) · [着色节点上下文](../../source/blender/nodes/shader/node_shader_tree.cc) · [节点编辑器](../../scripts/startup/bl_ui/space_node.py)

**快速筛选。** 在 `SO_FILTER_OB_TYPE` 聚合中加入独立过滤位，先识别贴花变体，再处理普通 Empty。同步 RNA、Outliner 类型面板和行图标。GN 副本在实例域管理，Outliner 呈现场景中的原型和宿主。[过滤枚举](../../source/blender/makesdna/DNA_space_enums.h) · [RNA](../../source/blender/makesrna/intern/rna_space.cc) · [树过滤](../../source/blender/editors/space_outliner/outliner_tree.cc) · [Outliner UI](../../scripts/startup/bl_ui/space_outliner.py)

**同步。** `Instance::object_sync` 的可渲染类型列表当前排除了 Empty。对 Decal 变体增加专属分派，复用 `ObjectRef` 的评估矩阵、实例索引、可见性和属性请求。GN 的 `ensure_geometry_instances()` 会把多数对象引用转换为几何集，检查涉及转换的实例链，按灯光、相机等保留引用的先例处理贴花。依赖图更新时同步材质、变换和实例属性变化。[EEVEE 对象分派](../../source/blender/draw/engines/eevee/eevee_instance.cc) · [Object Info](../../source/blender/nodes/geometry/nodes/node_geo_object_info.cc) · [实例引用转换](../../source/blender/blenkernel/intern/geometry_set_instances.cc)

## 渲染方案评估

EEVEE 将 Principled 输入计算成漫反射、高光等光照闭包，再紧凑编码进 GBuffer。Base Color 和 Metallic 的原始值很难从闭包反解。`GBUFFER_LAYER_MAX` 为 3，逻辑 bin 还规定闭包用途，与实际压紧后的物理层有区别。普通介质常用漫反射和反射两层，纯金属常用一层，Coat 可能占第三层。`sd.emission` 走辐射值和 Emission pass。[GBuffer 类型](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_types.bsl.hh) · [写入](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_write.bsl.hh) · [读取](../../source/blender/draw/engines/eevee/shaders/eevee_gbuffer_read.bsl.hh) · [延迟表面](../../source/blender/draw/engines/eevee/shaders/eevee_surf_deferred.bsl.hh)

| 路线 | 合成方式 | 适用条件与代价 |
|---|---|---|
| A · 写后合并闭包 | 对相容的漫反射和高光闭包分别混色，合并为单一粗糙度和法线，再编码 | 适合严格要求在 GBuffer 写完后合成的项目。Base Color、Metallic 只能近似，高光能量和形状有偏差，还要处理量化与重分类。 |
| B · 写后追加闭包 | 按 `(1-a) × 接收 BRDF + a × 贴花 BRDF` 保留两套高光和法线 | 两份普通半覆盖材质常需 `2 + 2 = 4` 层，已超过现有上限。扩层牵涉分类、光照和反射成本，重叠贴花继续增加压力。 |
| C · 写前累积输入，推荐原型 | 按通道累积贴花，在接收 Principled 输入端合成，复用标准闭包生成与 GBuffer 写入 | 能逐通道修改湿迹、划痕和喷漆。需要额外屏幕附件、材质编译变体和可识别的 Principled 输入。 |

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

阶段 0 只对优先路线做 GPU 原型。若需求限定为写后合成，优先评估 A 的画质损失。B 适用于确需两套独立高光且接受扩层的场景。另一种做法是导出完整接收面参数，贴花合成后再重建闭包。这需要额外保存颜色、金属度、粗糙度、法线、IOR、高光强度与染色、多散射选项等信息，并再次求值。C 只缓存贴花贡献，接收材质保留自己的其他输入。

### 贴花投射和通道合成

1. **投射。** 先做视锥和屏幕包围矩形裁剪。用当前采样的深度和逆视投影矩阵恢复世界位置 `P`。设 `M` 为贴花实例矩阵，`size` 为正的局部全尺寸，`q = (inverse(M) × vec4(P, 1)).xyz / size`。各轴 `abs(q) ≤ 0.5` 时 `UV = q.xy + 0.5`。跳过背景、奇异变换及盒外像素。相机在盒内或跨近裁面时仍须覆盖有效区域，每实例每像素只累积一次。盒体仅限定投影，深度和阴影由接收几何提供。
2. **覆盖。** `D` 为变换后的单位投射方向。以 `dot(Nref, -D)` 排除背侧并做角度平滑衰减。盒边按局部边界距离、屏幕淡出按投影视图占比计算。`a = saturate(Alpha × 对象不透明度 × 边界权重 × 角度权重 × 屏幕权重)`。Alpha 只参与一次覆盖计算，贴花编译变体绕开普通透明抖动与已预乘闭包的重复加权。
3. **排序。** `Sort Order` 从低到高，平级按原型及宿主身份和实例持久路径排序。相同拓扑的动画、视口更新与文件重开必须可复现。拓扑重排时有严格遮盖要求的原型使用不同排序值。合批只合并保持顺序的相邻记录。
4. **独立通道。** C 中每个启用的通道有预乘值 `S` 和权重 `W`，初值都为 0。每次写入 `S' = a × v + (1-a) × S`、`W' = a + (1-a) × W`。接收值 `R` 的合成结果为 `S + (1-W) × R`。关闭通道相当于该通道的 `a = 0`。颜色在线性空间合成，Metallic 和感知 Roughness 分别混合。两层半透明同通道的预期值是 `0.5 × 上层 + 0.25 × 下层 + 0.25 × 底材`。
5. **法线。** 将投影 U 轴投到 `Nref` 的切平面并正交化，用投影 V 轴选择副切线符号，镜像只处理一次，掠角退化时淡出。C 用预通道参考法线构造投影基底，记录相对参考法线的世界空间扰动与权重。接收求值时将扰动从参考基底旋到实际 shading normal，归一化并检查几何法线半球。平坦贴图 `(0,0,1)` 与零强度必须保留底材凹凸。A/B 可从接收闭包法线建立基底。贴花版 Normal Map 显式取得投影基底，常规实现依赖网格切线。[Normal Map](../../source/blender/gpu/shaders/material/gpu_shader_material_normal_map.bsl.hh)
6. **发光增量。** 若纳入扩展，按 `Erecv + Σ(a × Edecal)` 累加线性 HDR 辐射，在标准辐射和 Emission pass 写出前合入。单独验证接收面原有自发光、重叠顺序和 Alpha。

### EEVEE 接入约束

- **材质编译。** 保留普通 `Surface` 材质和 `Material Output`。为 Decal draw 建立独立编译用途，复用现有节点树并取得唯一 Principled 输入图，材质坐标改以投射坐标提供。`Write Channels` 由对象保存，不复制共享材质。阶段 0 决定由普通 Principled 输出和 Material Output 自动取得参数，或在节点树加一个只声明通道数据的轻量 Decal 输出。避免新 Material Domain。Filter 域和依赖接收网格专有属性的图提供具体诊断。缓存键区分 Surface、Decal 参数求值和 Decal receiver 变体。[材质编译](../../source/blender/draw/engines/eevee/eevee_material.cc) · [Principled BSL](../../source/blender/gpu/shaders/material/gpu_shader_material_principled.bsl.hh)
- **闭包上界。** 静态 `Metallic = 1` 可令编译器裁去 Diffuse。可接收变体须考虑贴花使介质与金属互换、反射变彩色的可能，校正材质标志、`to_gbuffer_bin_count` 和层数。只给有此需要的材质与视图增加成本。另测画面中只有纯金属接收面时的分配。[Principled 编译标志](../../source/blender/nodes/shader/nodes/node_shader_bsdf_principled.cc) · [闭包计数](../../source/blender/draw/engines/eevee/eevee_material.hh)
- **接收资格。** C 在接收表面求值时检查当前对象和材质资格。实例化网格按其原型对象开关处理。预通道法线按需分配，可能只有 `1×1`，启用投射角和法线时同步申请、绑定并检查写入。`object_id_tx` 依赖 raycast，只有 16 位且有 stencil 复用。A/B 应从接收表面显式输出资格掩码。[资源分配](../../source/blender/draw/engines/eevee/eevee_renderbuffers.cc) · [视图绑定](../../source/blender/draw/engines/eevee/eevee_view.cc) · [深度预通道](../../source/blender/draw/engines/eevee/shaders/eevee_surf_depth.bsl.hh)
- **时序和同步。** `StencilClassify` 已在 `gbuffer_ps_` 尾部，提交后紧接光照和硬件光追消费者。A/B 需把合成放在分类前，或在写后重做分类并保留用户 stencil。显式处理附件读写依赖、对象标识、NPR payload 及反射输入。C 在预通道后写独立附件，切换为只读后再供接收材质采样。[延迟管线](../../source/blender/draw/engines/eevee/eevee_pipeline.cc)

### 资源预算

按单视图单份未压缩纹理估算，`MiB = 宽 × 高 × 每像素字节 / 2²⁰`。每行是独立增量或备选布局。实际峰值还取决于附件寿命、对齐、纹理池复用、闭包上界和后端。默认双 bin GBuffer 的示例按两层 4 B header、每 bin 两层 4 B 闭包数据和一层 4 B 法线计算。[层数](../../source/blender/draw/engines/eevee/eevee_pipeline.hh) · [纹理格式](../../source/blender/draw/engines/eevee/eevee_gbuffer.hh)

| 用途 | B/像素 | 1920×1080 | 3840×2160 |
|---|---:|---:|---:|
| C 四通道原型，颜色 RGBA8、扰动 RGBA16F、粗糙度和金属度各 RGBA8 | 20 | 39.55 MiB | 158.20 MiB |
| C 紧凑候选，两个标量各用 RG8 保存值和权重 | 16 | 31.64 MiB | 126.56 MiB |
| 额外预通道法线，视图原先未启用时 | 4 | 7.91 MiB | 31.64 MiB |
| 可选发光 RGBA16F | 8 | 15.82 MiB | 63.28 MiB |
| A/B 若需完整双 bin GBuffer 副本 | 32 | 63.28 MiB | 253.13 MiB |
| 额外一个闭包 bin 的数据和法线 | 12 | 23.73 MiB | 94.92 MiB |

RGBA8 颜色方案以线性 LDR 为前提。紧凑布局需实测目标后端的 RG 混合、各附件独立覆盖率和量化误差。无可见贴花时跳过投射提交及全尺寸贴花附件。有贴花时按屏幕覆盖裁剪并复用每视图累积缓冲。测量时分别记录清屏、投射写入、接收材质读回、重叠次数与材质复杂度。

## 开发阶段和通过条件

每阶段形成独立可回滚变更。可单测的投影、排序、属性和 ID 生命周期先建立失败用例。GPU 工作先固定相机、灯光、采样、色彩管理和无贴花参考图，按线性数据读回比较。

| 阶段 | 开发内容 | 通过条件 |
|---|---|---|
| 0 · Vulkan 可行性 | 临时原型贯通一条优先路线，构造平面、法线斜墙、纯金属和两个重叠盒。用普通 Principled 手工 Mix 作为 C 的参考图。 | 对照 Alpha 0、0.5、1，逐通道写零、Metallic 1→0、平法线、90° 旋转和镜像。记录闭包数、编译标志、资源占用和误差，依据结果确定一条实现路线与核心通道。 |
| 1 · 对象与编辑 | Empty 变体、选择和叠加层、单材质引用、RNA、材质上下文、筛选、接收开关。 | UI 和 Python 均能创建与赋材质。验证共享、单用户复制、撤销、链接、remap、切换变体、重开、删除后的 ID 计数，独立筛选与显示隐藏分别通过。 |
| 2 · 单贴花 | 接入对象同步、深度重建、投射 UV、接收过滤、选定的材质求值与标准延迟光照。 | 三个制作示例逐项通过。相同照明和采样下核对 Material Preview、Rendered 与 F12。背景、盒外、关闭接收对象和同物体上其他材质区域对照基线，验证移动遮挡、相机入盒及近裁剪。 |
| 3 · 散布与重叠 | GN 引用保留、实例属性上传、稳定排序、淡出、裁剪与合批。 | 先用三个实例验证三种属性与已知着色数值。覆盖眼睛、视口禁用、渲染隐藏、嵌套同名属性、缺失属性、Pick Instance、Realize 负例、动画与重开。双层半覆盖符合公式，同序相机运动时无跳变。 |
| 4 · 性能与回归 | 记录 0、100、1,000、3,000 实例在 1080p 和 4K 的 CPU 同步、GPU 时间与峰值显存。分别控制总覆盖率和重叠深度。 | 无贴花视图复核分配和图像基线。Vulkan 通过视口和 F12 图像读回，记录可用第二后端结果。复查 GBuffer、普通 Empty、材质槽、GN 同步和 NPR 场景。发光增量单列结果。 |

自动化用例按贴花功能组织，复用工作区 `test/release/cases/*` 发现机制、`test/eevee_gn_instance_sync` 的实例场景和现有图像比较方式。参考 [GBuffer 输出](../../tests/python/npr/test_gbuffer_output.py)、[实例属性稳定性](../../tests/python/npr/test_eevee_npr_instance_attribute_stability.py) 和 [材质槽测试](../../tests/python/npr/test_invalid_material_slots.py)。
