# K8C Ubuntu 只读视觉联调

目标为海康 GigE → 原 CameraWorker → 原 RKNN 推理／后处理 → Edge 首页“相机识别”。只读指相对于分选执行机构；采集期间相机会按原配置设置曝光、像素格式等。客户端使用本地 Edge 后台，视觉联调启动方式禁用分选启动。无需云、阀板、编码器或机器人。

## K8C 首次安装与 GitHub 更新

本节是 K8C 视觉联调发布的部署说明。适用于 RK3588 ARM64，图形界面从板卡桌面手动启动。首次安装使用 `full` 包，源码更新使用 `update` 包。两种发布都只运行视觉联调入口。

### 系统依赖

确认板上已有匹配当前内核及 NPU 驱动的 RKNN 头文件和运行库。在 K8C 上一次性安装系统依赖：

```sh
sudo apt-get install -y build-essential pkg-config qtbase5-dev qt5-qmake libopencv-dev python3-venv iproute2 libxcb-cursor0 libxkbcommon-x11-0
```

安装阶段需要访问 Python 软件源，也可在板上本地安装前使用 `PIP_NO_INDEX` 和 `PIP_FIND_LINKS` 指向包含 pip 和 Qt ARM64 wheels 的目录。Ubuntu 20.04 的 Python 3.8 / glibc 2.31 使用 `requirements-focal.txt` 中的 Qt 6.6 依赖。glibc 2.39 及以上使用项目主依赖。非标准 RKNN 路径须在板端本地安装及启动前设置 `RKNN_INCLUDE_DIR`、`RKNN_LIB_DIR`。

### Mac 首次打包和安装

从 `aisorting-edge` 根目录执行：

```sh
mkdir -p dist
bash deploy/k8c/package-release.sh full dist/aisorting-k8c.tar.gz
bash deploy/k8c/rollout-release.sh user@K8C dist/aisorting-k8c.tar.gz
```

打包生成归档和同名 `.sha256` 校验文件。输出文件已存在时请选择新名字。包中包含源码、海康 ARM64 SDK、RKNN 权重及视觉配置。用 `--ini PATH` 或 `--model PATH` 指定已有的工位配置与模型。首次部署和有计划的 SDK、模型或视觉配置升级均使用 `full`。完整包含内部使用的明文模型和 SDK，应保存在受控位置。

板端在独立版本目录校验 SHA-256、生成配置、编译、检查动态链接、执行原 pipeline 测试，并通过无显示的 QML 启动检查确认本地后台已连接。验证通过才替换 `current`。安装期间不会启动现有视觉硬件会话或注册开机自启。旧窗口继续运行已加载的版本，切换后重新打开即可。

### GitHub 源码更新

边缘端源码发布到 [aisorting-edge](https://github.com/Kim-Lou/aisorting-edge.git) 的 `main` 后，从 Mac 的 `aisorting-edge` 目录执行：

```sh
bash deploy/k8c/update-from-github.sh user@K8C
```

可追加分支或标签名。私有仓库使用 Mac 已配置的 Git 凭据。脚本在临时目录克隆指定引用，记录完整提交 SHA，由该提交构建更新包。K8C 继续使用当前版本留存的 SDK、模型、标签和视觉配置，沿用本机 Qt 设置。更新包按白名单收录源码，排除现场资源和本地未提交的文件。若某个版本依赖新的 SDK、模型或视觉参数，需重新制作完整包并配套验证。

[aisorting-cloud](https://github.com/Kim-Lou/aisorting-cloud.git) 是独立的云端源码地址。当前对应的本地目录只有一期设计和任务文档，运行服务和设备 API 地址待实现及配置。

### 版本检查、启动和回退

在 K8C 执行以下命令。先用 `version` 记录当前版本。需要验证相机时，在相机空闲且允许采集的时段运行 `check` 和 `smoke`。从板卡已登录的图形终端执行 `run`。

```sh
base="$HOME/.local/share/aisorting-edge"
"$base/current/vision" version
"$base/current/vision" check
"$base/current/vision" smoke
"$base/current/vision" run
```

如需回到已验收版本，退出旧窗口，从 `$base/builds` 查到目标目录名（例如 `build.a1b2c3d4`），然后执行：

```sh
bash "$base/current/ai-sorting-edge/deploy/k8c/rollback-release.sh" build.a1b2c3d4
```

回退与部署使用同一把锁，原子切换 `current`，随后从图形终端重新启动客户端。旧版本目录保留供回退。

## Mac 一键 SSH 联调部署与更新

先在板上备好下文所列 Qt5、OpenCV、RKNN 开发及运行环境、python3-venv 和 flock，并确认 Mac 可以 SSH 登录该板。进入本地 aisorting-edge 后，首次部署和后续更新使用同一条命令。使用现场配置时每次传入相同的 --ini 和所需的 --model。

```sh
bash deploy/k8c/ssh-debug.sh user@K8C
```

脚本打包两款明文 RKNN，通过 SSH 传输并校验 SHA256，在板上独立目录 prepare、编译、安装或复用 Python 依赖。仅改界面或模型时复用上次的原生程序。若更换系统工具链或外部 RKNN SDK，应移走当前构建目录中的 native-hash 后重新部署。成功后原子切换 current，失败保留上一版本。每次上传完整调试包，历史成功版本保存在 ~/.local/share/ai-sorting-debug/builds。现场配置应保存在 Mac 端或版本目录之外。

部署完成不会占用相机或打断正在运行的客户端。需要验收时退出旧客户端，在板上执行：

```sh
~/.local/share/ai-sorting-debug/current/vision check
~/.local/share/ai-sorting-debug/current/vision smoke
~/.local/share/ai-sorting-debug/current/vision run
```

check 和 smoke 可以通过 SSH 执行，run 在 K8C 已登录的桌面终端执行。更新后重新打开客户端以加载新版本。本入口专供内部明文联调；正式出厂所需的预编译、模型加密及凭据配发仍需落实。

## 原 pipeline 回归与单臂扩展

SSH 更新后运行 `~/.local/share/ai-sorting-debug/current/vision core-tests`，在开发板独立构建并执行原有六组 Qt 测试，覆盖时钟、配置、后处理、跟踪、派单与阀板协议。源文件和测试随 Edge 联调包交付。TrackerWorker::sortTaskReady 是后续工位执行模块的任务入口。当前视觉预览继续独立运行；生产会话、执行模块路由、埃斯顿协议与标定、喷阀现场回归和运维功能仍需接通及验收。

## 从 Mac 准备包

在本地 aisorting-edge 目录执行。默认读取项目内 vision/config.ini，只导出 camera、model、yolo、pipeline 四段；若有现场已验收的 INI，请用 --ini 指定。可选 --model 指定与该 INI 配套的实际 RKNN 文件，将二者一起打包。默认随包携带配置指向的 model-n-1024-robotic.rknn。

```sh
python3 deploy/k8c/bundle.py /tmp/ai-sorting-k8c.tar.gz
scp /tmp/ai-sorting-k8c.tar.gz user@K8C:~/
```

将 user@K8C 换成现场账号与地址。每次部署解压到新目录，保留先前可用包。本地源码目录为 aisorting-edge；板端归档仍使用 ai-sorting-edge 作为顶层目录，以兼容已有升级与回退脚本。vision/src 固化已核对的视觉源码，third_party/mvs-sdk 提供对应头文件和 ARM64 运行库。默认模型位于 vision/models/model-n-1024-robotic.rknn，prepare 自动解析其路径并打印 SHA256。当前配置为 9 个类别，含塑料瓶、塑料管等；15 类目标选择属于 UI 规则，不会重写模型 ID 或名称。

## 板上部署

先确认 Ubuntu ARM64、与板卡 NPU 驱动匹配的 RKNN Runtime、rknn_api.h、librknnrt.so，以及已登录的本地图形会话。Qt5 用于原 worker，Qt6/PySide6 用于新版界面。建议使用 K8C Ubuntu 24.04 镜像；pip 安装以实际 ARM64 wheel 兼容性为准。普通开发工具可通过系统包安装：

```sh
sudo apt install build-essential pkg-config qtbase5-dev qt5-qmake libopencv-dev python3-venv iproute2
mkdir -p ~/ai-sorting-vision-release
cd ~/ai-sorting-vision-release
tar xzf ~/ai-sorting-k8c.tar.gz
cd ai-sorting-edge
bash deploy/k8c/vision.sh prepare
bash deploy/k8c/vision.sh build
bash deploy/k8c/vision.sh ui-deps
```

非标准 RKNN 安装可在构建和运行前导出 RKNN_INCLUDE_DIR 与 RKNN_LIB_DIR。离线安装可为 pip 设置 PIP_NO_INDEX 和 PIP_FIND_LINKS 指向与目标 Python / ARM64 对应的 wheel 目录。prepare 输出相机 IP、标签数量和模型摘要，按需要用 LEGACY_INI 或 prepare --model /绝对路径 选择现场文件。生成的 vision.ini 和虚拟环境默认位于 ~/.local/state/ai-sorting-vision/；不同部署可设置不同 AI_SORTING_STATE_DIR。

## 现场联调与验收

先退出占用相机的 MVS 客户端或旧工位程序，确认相机供电、千兆网口及板卡相机网段。依次执行：

```sh
bash deploy/k8c/vision.sh check
bash deploy/k8c/vision.sh smoke
bash deploy/k8c/vision.sh run
```

1. check 检查动态库、相机目标 IP 的路由，并通过 MVS 枚举核对配置 IP。枚举失败或目标缺失时先排查网段、供电、数据线和 SDK。
2. smoke 启动同一个视觉可执行文件，要求在 45 秒内获得三帧成功推理的 JPEG 结果，然后退出释放相机。可用 VISION_TIMEOUT 调整超时。空标签表示该帧无目标；用已知类别实物核对 ID 对应名称、框或掩膜与图像是否吻合。超时应检查模型、NPU 驱动、取帧和 stderr。
3. run 在 K8C 的图形终端启动 Edge，页面默认打开“相机识别”。核对画面实时变化、标签、置信度；移开物料时检查目标消失。此启动方式仅用于视觉联调，不启动机械臂或喷阀程序。关闭窗口结束联调。脚本不会注册开机自启。

“设置 → RGB 相机”中的“识别模型”可选择 model-n-1024-robotic 或 model-n-1024-robotic-final。“部署配置”读取 prepare 指定的模型。切换会重新启动视觉进程，选择保存在当前用户的 Edge 设置中。两款模型共用当前配置的标签表，请在 K8C 上分别使用已知物料核对标签和识别框。

两款 robotic 模型按工位确认的类别顺序显示，ID 0–8 依次为塑料瓶、塑料管、塑料盖/盒、塑料袋/膜、纸皮、木板、利乐包、易拉罐、泡沫。这九种物料可选，其余六种置灰。更新默认部署时重新执行 prepare，以刷新已生成的 vision.ini。

### 统一 RGB 跟踪基线

视觉程序使用 phase5（cef033e）的跨帧关联和掩膜合并。切换首页视图保留相机会话。每个 EDGE_FRAME 增加 tracks 数组，用 detectionIndex 对应本帧检测，captureMs 为进程内采集时间，bboxPx 为图像坐标，trackId 只在当前会话有效。首帧、幽灵和黑名单抑制的检测不可作为新抓取任务。推理标签仍展示本帧原始类别。

默认沿用 phase5 固定帧数去重。在 [pipeline] 显式设置 adaptive_blacklist=true 后，启用来自 adaptive-blacklist（6922c9e）的离开视野清退思路，同时按首次派发时间和条目数量设限。recent_fired_blacklist_max_ms 默认 30000，recent_fired_blacklist_max_entries 默认 128。edge-skip-trigger（02b3c08）的上下边缘容差用于生成 touchesEdge 观察标记，edge_filter_tolerance_px 默认 10。该分支原有出视野触发会改变原多帧合并语义，因此未作为默认策略。观察数据暂未接执行器；相机像素框不能直接作为控制柜抓取坐标。新增策略须经现场回放评估，板端 core-tests 包含固定窗口和自适应超时用例。

进入设置先确认感知方式和执行方式，再初始化所选硬件。所有必需模块成功后才开放调参；修改定义或重启后重新初始化。Mac 调试可模拟六种组合；K8C 目前仅有 RGB 枚举及视觉联调，控制柜、阀板和 NIR 反馈待接入，整站调参保持锁定。识别模型位于 RGB 相机，跨帧关联阈值、丢失和更新帧数位于工程详情。保存后按本机设置覆盖部署 INI，重启视觉进程等待新帧。后台拥有视觉进程，使用 tracker 完成本帧关联后的回执判定就绪，空检测帧也可以就绪。断流超过五秒、进程退出或模型切换后撤销就绪。没有真实跟踪回执时模拟客户端也禁止开始；K8C 只读联调仍禁止执行动作。
