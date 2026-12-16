# EEVEE 投射贴花系统

## 制作流程

1. 在 EEVEE 场景用 Shift+A → Empty → Decal 添加投射盒。为它选择普通 Surface 材质，将盒子放到网格表面。局部 -Z 沿箭头方向投射，XY 对应 0 到 1 的 UV。用 Size 限制投射范围，用 Sort Order 控制叠放次序。数值大的后绘制。Outliner 的 Decals 筛选项可单独控制列表显示。
2. 默认使用完整材质。将图像颜色连接到 Principled 的 Base Color，遮罩连接到 Alpha。也可通过 Transparent BSDF 与 Mix Shader 制作遮罩。Blend Factor 乘以材质有效 Alpha，控制贴花与可见表面的混合比例。
3. 在贴花数据面板或贴花材质的 Settings → Surface 中编辑共享设置。需要湿迹时开启 Individual Channels，只勾选 Roughness 并调整影响系数。展开 Object Overrides，第一列决定该项是否由对象覆盖，第二列控制写入，滑块调整影响系数。接收网格的 Object Properties → Visibility → Receives Decals 控制整个对象，接收材质的 Settings → Surface → Decal Response 按材质槽限制通道。
4. 需要覆盖已有凹凸时使用默认贴花法向，贴花 Normal 留空，遮罩内部取 1。Combine Normal 保留底层凹凸并叠加贴花细节。用单张灰度图时，将其接入 Bump 的 Height，再将 Bump 输出接到 BSDF 的 Normal。Invert 反转凹凸。需要视差时用 Image to Closure 提供高度，Parallax 的 UV 输出同时驱动底色、遮罩和法线贴图。
5. 在 Decal Info 中取 Edge Distance 和 Facing，经 Map Range 或 Color Ramp 处理后乘进材质 Alpha。Edge Distance 从盒子 XY 边缘的 0 变化到中心的 1，Depth 从入射侧的 0 变化到远侧的 1。Screen Size 表示投影包围框较长边相对于视图的比例。[节点实现](../../source/blender/gpu/shaders/material/gpu_shader_material_decal_info.bsl.hh)
6. 散布时将 Object Info 的 As Instance 打开，连接 Instance on Points。用 Store Named Attribute 在实例域写入任意名称，在材质 Attribute 节点选择 Instancer 并填写同名属性。Object 类型用于原型对象属性。保持实例引用，Realize Instances 会消除 Empty 投射器。[实例及通道测试](../../tests/python/npr/decal/test_render.py)

## 为什么在可见性之后合成

EEVEE 的预通道负责深度和采样覆盖。Dithered 表面通过覆盖测试后，普通延迟材质把接收许可写入 GBuffer 表头。穿过镂空区域时，读取的是露出的后方表面，按它自己的深度、投射范围和接收许可处理。Blended、背景以及缺少许可的像素跳过合成。贴花只使用一次有效 Alpha，复用接收面的几何覆盖、深度和对象身份。[可见性回归](../../tests/python/npr/decal/test_visibility.py)

合成在标准材质提交完成后、Stencil 分类前执行。完整覆盖使用贴花闭包，部分混合时按漫反射、高光和涂层匹配闭包，对相互竞争的光照响应使用 EEVEE 采样。逐通道模式针对可用的闭包分量插值。单写 Roughness 保留已经计算的反射颜色，直接编辑 Principled 的粗糙度输入还会重算反射能量。发光按替换或相加写入 Combined 和 Emission。[合成着色器](../../source/blender/draw/engines/eevee/shaders/eevee_surf_decal.bsl.hh) · [材质对照](../../tests/python/npr/decal/test_surface.py)

投射盒按顺序和稳定实例键排序。仅连续、投射范围互斥且状态一致的实例合并绘制。批次之间同步图像写入，避免重叠投射时读到上一层写入前的数据。性能面板的 Deferred.Decals 记录合成阶段时间和绘制批次数。评估总开销时还需对照完整 Deferred 阶段。[绘制调度](../../source/blender/draw/engines/eevee/eevee_decal.cc) · [延迟管线](../../source/blender/draw/engines/eevee/eevee_pipeline.cc)

当前目标是 EEVEE 主视图中的普通延迟网格表面。SSS、折射、体积、NPR 专用材质及前向路径留待独立评估。Decal Info 提供投射与表面几何信息。Bump 和视差改变着色与采样坐标，真实轮廓和碰撞形状由网格提供。
