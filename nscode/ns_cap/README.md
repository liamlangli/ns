# NS Capture

用 iPhone 扫描静态房间，直接在 iPhone（或 Apple Silicon Mac）上训练 3D Gaussian Splatting 模型并回放拍摄路径。相机运行库通过 ARKit 把同一帧的 RGB、内参、公制位姿和可用的 LiDAR 深度交给 NS。

## 拍摄与本地训练

从仓库根目录构建工具链并生成 Xcode 工程。

```sh
make -j8 bin/ns std
bin/ns project nscode/ns_cap
open nscode/ns_cap/bin/ns-cap.xcodeproj
```

在 Xcode 中选择 **ns-cap iOS**、签名团队和支持 ARKit 世界跟踪的 iPhone，运行 App。允许相机访问后即可取景，点 **Scan room** 开始保存关键帧。保持手机竖直，沿房间缓慢走动，把镜头转向墙角、门洞、地面和较高处。相邻画面应有足够重叠。iPhone 通过 Metal 显示 1080 × 1440 的全屏取景，SwiftUI 控件使用 iOS 26 及以上的 Liquid Glass。支持 LiDAR 的设备采到可信深度后会显示 **LiDAR**。

开拍前可选择焦段。**0.5×** 和 **Tele** 仅在 ARKit 世界跟踪能使用对应物理镜头时显示，**2× Crop** 是主摄的中心裁切，同时校准 RGB 内参和深度范围。开始保存关键帧后，焦段锁定至停止扫描。训练帧为 448 × 448 RGB。

跟踪正常时，App 按新视角和新增表面覆盖选关键帧，折返时也会保留连接路径所需的视角。每采集 8 帧以及点击 **Stop** 或达到 120 帧时，扫描会原子写入「文件 → 我的 iPhone → NS Capture」中的 `capture-*.nscap`。训练至少需要两个关键帧。

在 iPhone 上点取景页的网格按钮打开 **Library**，同一条记录的扫描（`.nscap`）与训练模型（`.nsgs`）按同名主干合并为一张记录卡片。点预览图查看记录，在卡片右上角的菜单里可一起重命名、导出或删除整条记录；点 **Select** 可多选或全选，并批量导出或删除；点 **Import** 可复制 `.nscap` 或 `.nsgs` 到历史。桌面版仍可通过 **Open** 打开文件。

停止采集（至少 2 帧）或从 **Library** 打开尚未训练的扫描后，界面会自动以 **Capture** 模式循环播放关键帧视频，并提供 **Play / Pause** 与蓝色 ✨ 训练按钮（选择 **This iPhone** 或 **Train Farm**，再选 **Standard** 或 **Detail**）：
- 端上按帧增量调度 Metal 训练，不阻塞触控交互，每完成一轮实时刷新三维高斯预览并支持边训练边通过底部摇杆移动或滑动视角观察，同时自动保持屏幕常亮（iOS `idleTimerDisabled`）；
- 取景框底部进度条显示训练进度，可随时点 **Cancel training** 取消并释放 GPU 缓冲；
- 房间扫描优先用可信 LiDAR 深度反投影成世界坐标点，在体素中去重后初始化高斯。有足够深度时，以 ARKit 位姿和可信深度约束训练；深度不足时使用 RGB 多视角估深。房间训练逐帧上传关键帧；
- 训练完成后自动将同主干 `.nsgs` 模型保存至「文件 → 我的 iPhone → NS Capture」并与扫描文件配对。在记录顶部可随时切换 **Capture**（回放扫描关键帧视频）与 **Model**（3D 第一人称自由行走）模式。

也可以通过「文件」或 AirDrop 将 `.nscap` 传到 Apple Silicon Mac 上用 CLI 训练或直接用桌面版 `ns_cap` 打开训练。

## 局域网 Train Farm

在有 Metal 和 Xcode 的 Apple Silicon Mac 上，从仓库根目录执行以下命令。每台 Mac 独立接收一个任务。原有本机训练和 CLI 均可单独使用。

```sh
make -j8 bin/ns std
cd nscode/ns_cap
./farm/start
```

前台运行会显示电脑名称、端口和 16 位配对码，按 Ctrl+C 停止。也可用 `./farm/start --background` 为当前登录会话启动后台服务，`./farm/start --code` 查看配对码，`./farm/start --stop` 停止后台服务。服务日志在 `bin/train/farm.log` 和 `farm-error.log`。升级时先停止再启动。配对码保存在权限为 0600 的 `bin/train/pairing-code`，清理构建目录会重置配对。

1. 同一局域网内，允许 Mac 接收入站连接，允许 iPhone 使用本地网络。取景页或记录页点电脑图标打开 **Train Farm**，或在 ✨ / Retrain 里选择 **Train Farm**。
2. **Nearby** 通过 Bonjour 发现 `_nscapfarm._tcp`。选择电脑并输入配对码，点 **Save Farm**。如果网络禁用了多播，可在 **Manual** 填写主机名或 IP 和 TCP 端口 9644。设备间仍需可互访。手机用钥匙串保存该目标的配对码，并记住上次打开的队列。
3. 选择训练精度后点 **Add to queue**。手机通过带预共享密钥的 TLS 把当前扫描发给 Mac，Mac 按队列调用同一份 `train` 程序。发送结束后即可离开页面，训练在 Mac 上继续。之后随时打开 **Train Farm** 查看队列和进度。某个任务显示 **Ready** 后点 **Claim**，模型会校验并写入同名 `.nsgs` 再打开；正在本机扫描或训练时则只保存到资料库。重训在 claim 成功后才覆盖旧模型，原始扫描保留。排队或训练中的任务可以取消，已结束的任务可以移除。上传中断需要重新发送这一次；已经入队的任务不受断线影响。

新生成的 iOS 工程通过 `apple/BonjourServices.txt` 声明发现类型，请使用当前仓库编译的 `bin/ns` 生成工程。

## 命令行训练与查看

在仓库的项目目录运行训练目标。下面的两个路径可换为自己的输入和输出；CAP3 / CAP4 房间扫描默认以 1,080 步为目标（12–75 轮），加 `--detail` 以 2,880 步为目标（24–180 轮）。旧版非房间扫描默认运行 64 层视差平面扫描与 30 轮训练（不足 12 帧的小规模采集会自动补足至至少 240 步），附加 `--detail` 可开启 128 层精细平面扫描与 80 轮以上训练。

```sh
cd nscode/ns_cap
../../bin/ns run train ~/Downloads/scene.nscap ~/Downloads/scene.nsgs
../../bin/ns run train ~/Downloads/scene.nscap ~/Downloads/scene.nsgs --detail
```

训练器通过 NS 的 `gpu` 模块使用无窗口 Metal 设备。在没有足够 LiDAR 数据时，GPU 在至多 9 个种子视角上做双邻域平面扫描（约 0.18–8.3 米）。CPU 按训练视角投影与排序高斯并构建 8 × 8 像素小块索引，GPU 合成 RGB 并反向传播解析偏导，更新最多 262,144 个高斯。按透射率与透明度将像素 RGB 平方误差分配给可见高斯，优先沿最长轴分裂平均误差高的高斯，每次最多增加三分之一。训练缓冲按初始数量和可用分裂轮次估算容量。含六帧以上的训练会调整曝光和白平衡；RGB 初始化的训练也会调整相机位姿。每轮输出平均 RGB 均方误差和 PSNR，结束时显示总耗时。

将生成的 `.nsgs` 存入 iPhone 的「文件」，点 **Open** 或在 **Library** 中打开。在 **Model** 模式下，按住屏幕中下方的摇杆可前后左右漫游，在屏幕其余区域滑动可转动第一人称视角（支持左手摇杆、右手转视角的双指同时操作）。在摇杆外双指张开可缩小视野，捏合可扩大视野，焦距范围为原始值的 0.325–5.0 倍。点 **Reset** 恢复原始视野和位置；Mac 上可拖动摇杆或用 `WASD` / 方向键移动，按住左键在画面上拖动可转动视角，也可点 **Reset** 重置视角。若目录中存在同主干 `.nscap`，可直接在 **Capture**（视频回放）与 **Model**（3D 自由行走）之间切换。模型查看以 60 FPS 为目标。Mac 上也可直接打开 `.nsgs` 或 `.nscap` 预览和训练。

```sh
../../bin/ns run ns_cap ~/Downloads/scene.nsgs
```

## 表示与验证

房间扫描把完整的竖屏视野重采样至 448 × 448 RGB，并分别校准水平和垂直焦距。iPhone 仅在显示时居中裁切，存档使用完整视野。LiDAR 在世界空间用 3.2 厘米体素去重，最多用 87,381 个高斯初始化。高斯初始方向取自局部表面与 RGB 边缘，深度梯度在训练前约三分之二逐渐减至零。查看器用 Metal 绘制各向异性高斯，并在 448 × 448 浮点纹理上按深度混合。反光、大幅运动物体和缺乏拍摄覆盖的区域仍会影响重建。

两种文件都以 4 字节魔数和小端 u32 计数开头。新扫描使用 `CAP4`（448 × 448），旧版 `CAP3`（384 × 384）仍按原分辨率训练。两者的每帧含相机的 16 个 f32（右、上、后轴，世界位置与 fx、fy、cx、cy）、RGB8、64 × 64 对齐深度及相对首帧的 u32 毫秒数。深度为小端 u16，低 15 位是毫米数，最高位表示高置信度，零表示缺失。`NGS4` 在原有 `NGS3` 相机及高斯数据之后追加 u32 路径点数，每个点包含相机的 16 个 f32 和一个 f32 回放秒数。模型相机和路径内参统一换算至 384 × 384 坐标，保留原有模型格式。读入仍支持 `CAP1`、`CAP2` 和 `NGS1`–`NGS3`。

在仓库根目录运行测试。测试在旋转和平移后的相机位姿下对照中心差分逐一检查 `NGS3` 全部 23 个有效高斯参数、6 个曝光参数和 6 个相机位姿自由度的解析梯度，验证模型打包转换与 Adam 多步收敛；在 Mac 上还实际运行 Metal 计算内核，逐项对照 CPU 参考梯度与损失，并验证近距深度平面扫描恢复。

```sh
bin/ns test nscode/ns_cap
bin/ns test --cpu nscode/ns_cap
```
