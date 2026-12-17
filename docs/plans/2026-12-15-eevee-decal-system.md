# EEVEE 投射贴花系统

## 贴花链接

投射和网格贴花共用「数据属性 → 贴花链接」。在贴花上新建接收集合，从大纲视图拖入物体或集合。也可以先选择接收物体，最后选中贴花，点击列表旁的加号。勾选表示包含，取消勾选表示排除。列表只有排除项时，其余物体都可接收。有包含项时，仅包含的物体可接收。清除集合引用恢复默认范围。物体的接收开关和材质的通道限制仍生效。

多个贴花可以使用同一个接收集合，编辑其中的条目会影响所有使用者。每张贴花分别判断实例物体和原型的接收关系。当前列表中显式指定的实例物体优先，否则沿用原型的规则。

贴花与灯光分别计算接收关系。单个目标直接比较编号，多目标规则使用动态位表。纯包含或纯排除规则各用一行，混合规则用两行区分明确排除与未指定。相同规则共享存储。超过 GPU 存储缓冲区上限时提示并跳过需要查表的贴花。[链接回归](../../tests/python/npr/decal/test_linking.py)

## 制作流程

1. 在 EEVEE 场景用 Shift+A → 贴花添加投射盒，也可以在数据属性切换为[正交或屏幕网格贴花](2026-12-17-eevee-mesh-decal.md)。选择普通 Surface 材质，将盒子放到网格表面。局部 -Z 沿箭头方向投射，XY 对应 0 到 1 的 UV。接收面朝向投射器时才会接收投射。用 Size 限制投射范围，用 Sort Order 控制叠放次序。数值大的后绘制。Outliner 的 Decals 筛选项可单独控制列表显示。
2. 默认使用完整材质。将图像颜色连接到 Principled 的 Base Color，遮罩连接到 Alpha。也可通过 Transparent BSDF 与 Mix Shader 制作遮罩。Blend Factor 乘以材质有效 Alpha，控制贴花与可见表面的混合比例。
3. 在材质属性 → 贴花写入中编辑共享设置。制作湿迹时选择「按通道」，点击糙度旁的「仅此」，调低贴花材质的糙度。需要单独调整一个贴花时，在数据属性展开「当前物体覆盖」。选择「继承」跟随共享材质，「关闭」阻止写入，「写入」单独调整影响系数。接收网格的物体属性 → 可见性 → 接收贴花控制整个物体，接收材质的设置 → 表面 → 贴花接收通道控制各材质槽。
4. 需要覆盖已有凹凸时使用默认的「替换」，贴花 Normal 留空，遮罩内部取 1。法向选「合并」可以保留底层凹凸并叠加贴花细节。用单张灰度图时，将其接入 Bump 的 Height，再将 Bump 输出接到 BSDF 的 Normal。Invert 反转凹凸。需要视差时用 Image to Closure 提供高度，Parallax 的 UV 输出同时驱动底色、遮罩和法线贴图。
5. 「贴花信息」的「UV 边距」从投射平面 XY 边缘的 0 变化到中心的 1。「表面边距」沿接收面切平面测量到投射盒最近截边的世界空间距离，包括斜切时的前后盖。曲面按局部切平面近似。默认单位下将表面边距从 0～0.05 映射到 0～1，启用钳制，乘进材质 Alpha，即可制作 5 cm 的羽化。「投射深度」从入射侧的 0 变化到远侧的 1。「屏幕占比」取投影包围框宽高占视图比例的较大值。[边距测试](../../tests/python/npr/decal/test_edge_distance.py)
6. 散布时将 Object Info 的 As Instance 打开，连接 Instance on Points。用 Store Named Attribute 在实例域写入任意名称，在材质 Attribute 节点选择 Instancer 并填写同名属性。Object 类型用于原型对象属性。保持实例引用，Realize Instances 会消除 Empty 投射器。[实例及通道测试](../../tests/python/npr/decal/test_render.py)

## 为什么在可见性之后合成

EEVEE 的预通道负责深度和采样覆盖。Dithered 表面通过覆盖测试后，普通延迟材质把接收许可写入 GBuffer 表头。穿过镂空区域时，读取的是露出的后方表面，按它自己的深度、投射范围和接收许可处理。Blended、背景以及缺少许可的像素跳过合成。贴花只使用一次有效 Alpha，复用接收面的几何覆盖、深度和对象身份。[可见性回归](../../tests/python/npr/decal/test_visibility.py)

合成在标准材质提交完成后、Stencil 分类前执行。完整覆盖使用贴花闭包，部分混合时按漫反射、高光和涂层匹配闭包，对相互竞争的光照响应使用 EEVEE 采样。逐通道模式针对可用的闭包分量插值。单写 Roughness 保留已经计算的反射颜色，直接编辑 Principled 的粗糙度输入还会重算反射能量。发光按替换或相加写入 Combined 和 Emission。[合成着色器](../../source/blender/draw/engines/eevee/shaders/eevee_surf_decal.bsl.hh) · [材质对照](../../tests/python/npr/decal/test_surface.py)

投射盒按顺序和稳定实例键排序。仅连续、投射范围互斥且状态一致的实例合并绘制。批次之间同步图像写入，避免重叠投射时读到上一层写入前的数据。性能面板的 Deferred.Decals 记录合成阶段时间和绘制批次数。评估总开销时还需对照完整 Deferred 阶段。[绘制调度](../../source/blender/draw/engines/eevee/eevee_decal.cc) · [延迟管线](../../source/blender/draw/engines/eevee/eevee_pipeline.cc)

接收面的 NPR Tree 在贴花合成和延迟光照之后运行。贴花的法线与粗糙度参与同一次光照计算，NPR Input 和 Capture Image 读取合成后的表面。这样贴花与底材可以共享调色、明暗分段和轮廓处理。若 NPR Output 只输出常量或独立纹理，最终颜色由这条连线决定。[接收面回归](../../tests/python/npr/decal/test_npr_receiver.py) · [视口切换](../../tests/python/npr/decal/test_viewport.py)

接收范围为 EEVEE 主视图中的普通延迟网格表面。Principled NPR 使用专用的 G-Buffer 布局，贴花通道位与其光照标志重叠。该闭包、SSS、折射、体积及前向路径仍在支持范围之外。Decal Info 提供投射与表面几何信息。Bump 和视差改变着色与采样坐标，真实轮廓和碰撞形状由网格提供。
