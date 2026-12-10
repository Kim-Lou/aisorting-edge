# AI-Sorting Edge · K8C 部署手册

本手册是 K8C 的部署入口。**Ubuntu 24.04 ARM64 首装与打包已实现，待在目标镜像实机验收。** Ubuntu 20.04 ARM64 的 `v0.1.0` 使用下文的旧版流程。两个系统共用 GitHub Releases，附件按系统区分。首页运行于板子的本地图形会话，使用 `AI_SORTING_VISION_ONLY=1` 启动，供相机识别与跟踪联调使用。实际抓取和喷阀动作需另行集成及验收。

## Ubuntu 24.04 ARM64 首装

1. **刷机前在板外保存工位资产。** 备份 `~/.local/share/aisorting-edge/private/`，保留符号链接。备份 `~/.config/AI-Sorting/`，记录管理口和相机口的地址、相机网段、现有镜像和 Release。私有备份包含模型密钥，放入受控存储。新系统重新建立 SSH 信任，从本地终端核对主机指纹再授权 Mac 公钥。
2. **准备新系统。** 使用 [KICKPI 官方 K8C / RK3588 桌面镜像](https://doc.kickpi.com/products/download/download/#image)。确认 HDMI 桌面、SSH、两块网口，以及适配该镜像的 RKNN Runtime；将 `librknnrt.so` 注册到系统动态库搜索路径。板端需要访问 apt、Python 软件源和 GitHub Releases。确认 24.04 附件已发布，并选定对应标签。
3. **配发首装文件与资产。** 从 Mac 的 `aisorting-edge` 目录运行以下命令。将 `board` 换成新系统的账号与地址，`private_src` 指向受控备份。目标目录应为新的暂存目录。

   ```sh
   board=kickpi@192.168.3.34
   private_src=/path/to/backup/private
   ssh "$board" 'set -eu; umask 077; mkdir -p -m 700 ~/aisorting-bootstrap/binary'
   scp deploy/k8c/install-ubuntu24.04.sh "$board:aisorting-bootstrap/"
   scp deploy/k8c/binary/update "$board:aisorting-bootstrap/binary/"
   tar -C "$private_src" -cf - . | ssh "$board" 'set -eu; umask 077; mkdir -m 700 ~/aisorting-bootstrap/private; tar -xf - -C ~/aisorting-bootstrap/private'
   ```

4. **在 K8C 的桌面账号下执行首装。** 标签以下用 `v0.2.0` 举例，换成实际发布标签。脚本会调用 sudo 安装系统库，建立 CPython 3.12 / Qt 6.8.3 虚拟环境，并在校验、动态链接（含桌面 XCB 插件）、模型认证和离屏启动通过后启用 Release，再写入桌面自启项。

   ```sh
   bash ~/aisorting-bootstrap/install-ubuntu24.04.sh v0.2.0 ~/aisorting-bootstrap/private
   ~/.local/share/aisorting-edge/current/launch version
   ~/.local/share/aisorting-edge/current/launch verify
   ```

   发布前验收可把本地构建的归档和同名 `.sha256` 文件传到板上，在同一首装命令末尾追加归档绝对路径。首装仍使用同一套校验和激活步骤。省略归档路径时从 GitHub 下载。运行依赖均已安装时，首装跳过 apt。若厂商镜像的 hold 导致严格版本依赖冲突，先用 `apt-get -s --ignore-hold --no-remove` 模拟同一安装清单，审核受影响的软件包后再执行定向安装。

   失败后按错误提示修复，再用相同命令重试。已有 `private/` 且与备份不同会中止，以保留工位资产。完成后将暂存备份按现场的密钥保管要求移出板端。若使用备份的 Qt 设置，在启动客户端前恢复到该桌面账号。

5. **验收。** 从板端图形终端运行 `QT_QUICK_BACKEND=software ~/.local/share/aisorting-edge/current/launch run`，确认 HDMI 首页、登录后单实例自启。要求通电直达首页的工位，先按镜像自身的显示管理器设置桌面自动登录，再冷启动验收。相机空闲时用已知物料核对取帧、识别和跨帧跟踪。

## Ubuntu 24.04 ARM64 Release 打包

在与交付板一致的 **Ubuntu 24.04 ARM64 构建镜像**中，使用拟发布提交的干净源码和单独配发的海康 ARM64 开发 SDK（`third_party/mvs-sdk`）。准备匹配镜像的 RKNN 头文件和运行库，位置非默认时设置 `RKNN_INCLUDE_DIR` 和 `RKNN_LIB_DIR`。构建环境安装以下工具：

```sh
sudo apt-get install -y build-essential pkg-config qtbase5-dev qt5-qmake libopencv-dev python3.12
TAG=v0.2.0
REVISION=$(git rev-parse HEAD)
bash deploy/k8c/build-release-ubuntu24.04.sh "$TAG" "$REVISION" "dist/$TAG"
(cd "dist/$TAG" && sha256sum -c aisorting-edge-ubuntu24.04-arm64.tar.gz.sha256)
```

脚本执行原生编译和 pipeline 测试，用 CPython 3.12 编译字节码，并生成 `aisorting-edge-ubuntu24.04-arm64.tar.gz` 及同名 `.sha256`。在该 Git 提交对应的 GitHub Release 附上两个文件，再从一块干净 24.04 板执行首装和实机验收。公开附件只收录程序、Qt 资源及发布元数据，现场私有资产单独配发。后续更新使用下一节的同一个 GitHub 更新命令。 [发行记录](https://github.com/Kim-Lou/aisorting-edge/releases)

## 1. 已部署设备更新

在 Mac 的 `aisorting-edge` 目录执行。示例使用当前现场地址，换板时替换 SSH 目标。

```sh
board=kickpi@192.168.3.34
tag=v0.2.0  # 替换为对应系统已发布并验收的标签
bash deploy/k8c/update-from-github.sh "$board" "$tag"
ssh "$board" '~/.local/share/aisorting-edge/current/launch version'
```

脚本按板端系统选择附件，经 HTTPS 下载指定标签的 ARM64 压缩包及 SHA-256 文件，核对摘要与版本号，再检查本机动态库、两款模型的认证解密和 Qt 离屏启动。全部通过后，脚本原子切换 `current`，输出版本号与提交号。下载或自检失败时原版本继续可用。

**生效时机**：正在显示的首页继续运行已加载的版本。停止当前联调、退出旧客户端，在板端桌面终端执行以下命令，或在下次开机时由桌面自动启动。避免打开第二个实例。

```sh
QT_QUICK_BACKEND=software ~/.local/share/aisorting-edge/current/launch run
```

需要回退时，将更新命令的 `tag` 换成先前验收过且仍可下载的 Release 标签，重新安装并重开客户端。若模型或现场配置也有变更，需要恢复与该版本匹配的私有资产。

## 2. Ubuntu 20.04 新板首次配置（旧版）

1. 确认 Ubuntu ARM64 镜像、图形桌面、SSH 登录、板端 GitHub HTTPS 连通性，以及与镜像匹配的 RKNN Runtime、Qt5 和 OpenCV 运行库。现场首页使用 PySide6，原生视觉程序还需要自己的动态库。
2. 以实际运行桌面的账号在板端建立固定位置的 Python 环境。以下命令以已安装 Python 3.8 和 venv 的 Ubuntu 20.04 为例。

   ```sh
   base="$HOME/.local/share/aisorting-edge"
   mkdir -p "$base"
   python3.8 -m venv "$base/runtime-qt66"
   "$base/runtime-qt66/bin/python" -m pip install --only-binary=:all: \
     PySide6-Essentials==6.6.3.1 cryptography==41.0.7
   ```

3. 从工厂受控存储准备下表中的完整 `private/` 目录，通过 SSH 配发给运行账号。以下 Mac 命令适用于首次安装；若板上已有密钥，请先核对现有资产，避免混用密钥和模型。

   ```sh
   board=kickpi@192.168.3.34
   # 在包含已配套 private/ 的工厂资产目录执行
   tar -cf - private | ssh "$board" 'set -eu; umask 077; cd ~/.local/share/aisorting-edge; test ! -e private; tar -xf -; chmod 700 private; chmod 600 private/model.key'
   ```

   | 板端路径（相对于 private/） | 工厂配发内容 |
   | --- | --- |
   | config.ini | 现场视觉参数，模型路径的文件主名与加密模型名对应 |
   | models/robotic-labels.ini | 与模型类别 ID 顺序匹配的标签表 |
   | models/model-n-1024-robotic.enc、models/model-n-1024-robotic-final.enc | 启动自检需要两款加密模型 |
   | model.key | 与两款模型配套的 32 字节 AES 密钥 |
   | mvs/ | ARM64 相机 SDK 运行库，保留符号链接及 ThirdParty 子目录 |

   加密格式为 12 字节随机 nonce 后接 AES-256-GCM 密文和认证标签，附加认证数据为模型文件主名的 UTF-8 字节。每次加密使用新 nonce。运行时模型解密到匿名内存文件。具有设备完整读取权限的人仍可能取得本地密钥；当前方案未做硬件绑定。

4. 执行第 1 节的 Release 安装，再配置桌面自启。新板是否可交付以第 5 节的实机检查为准。

## 3. Ubuntu 20.04 桌面自启（旧版）

当前板的默认启动目标为 `graphical.target`，SLiM 已设置 `default_user kickpi` 和 `auto_login yes`。换板时先核对自动登录到正确的 XFCE 用户。以下命令在该用户的板端终端执行。

```sh
mkdir -p "$HOME/.config/autostart"
cat > "$HOME/.config/autostart/aisorting-edge.desktop" <<ENTRY
[Desktop Entry]
Type=Application
Name=AI-Sorting Edge
Exec=/usr/bin/env QT_QUICK_BACKEND=software $HOME/.local/share/aisorting-edge/current/launch run
Terminal=false
ENTRY
cat > "$HOME/.config/autostart/onboard-autostart.desktop" <<'ENTRY'
[Desktop Entry]
Type=Application
Name=Onboard
Hidden=true
ENTRY
```

第二个文件覆盖同名系统自启项。自动登录后，XFCE 通过 `current/launch` 打开首页，新 Release 沿用该入口。现场在空闲时安排一次冷启动：确认无需登录操作、首页只出现一次、屏幕键盘未弹出，设备保持待机。

## 4. Ubuntu 20.04 Release 打包（旧版）

在内部构建环境准备与目标镜像 ABI 匹配、来自同一版本的 `sorting_vision` 和 `mvs_probe` 两个 ARM64 ELF。下例在 Mac 的 `aisorting-edge` 目录运行。先将 `NATIVE_DIR`、`PYTHON38`、`QT_RCC` 分别设为 ELF 所在目录、CPython 3.8 可执行文件和 Qt rcc 的路径，将 `TAG` 和 `REVISION` 设为新标签及对应源码提交号。

```sh
mkdir -p "dist/$TAG"
asset="dist/$TAG/aisorting-edge-linux-arm64.tar.gz"
python3 deploy/k8c/binary/pack.py --native "$NATIVE_DIR" --python38 "$PYTHON38" \
  --rcc "$QT_RCC" --tag "$TAG" --revision "$REVISION" --output "$asset"
tar -tzf "$asset"
(cd "dist/$TAG" && shasum -a 256 -c aisorting-edge-linux-arm64.tar.gz.sha256)
```

在 GitHub 为对应提交创建 Release，附上生成的 `.tar.gz` 与同名 `.tar.gz.sha256` 文件。使用新标签发布每次修订。公开附件仅包含 ARM64 程序、CPython 字节码、Qt 资源、版本信息和启动更新脚本。模型、密钥、相机 SDK 及现场配置由工厂单独管理。[发行记录](https://github.com/Kim-Lou/aisorting-edge/releases)

## 5. 验收记录与故障定位

| 检查项 | 当前现场状态（2026-12-08） | 复核方式 |
| --- | --- | --- |
| GitHub 更新 | K8C 已下载、校验并激活 v0.1.0 | 第 1 节查版本；在板上执行 `~/.local/share/aisorting-edge/current/launch verify` 可重复离线自检 |
| 首页显示 | 已在 HDMI-2 对应桌面确认窗口 | 在本地显示器查看 AI-Sorting Edge 首页 |
| 桌面自启和虚拟键盘 | 已配置；当前 Onboard 已退出 | 下次冷启动按第 3 节验收 |
| RGB 识别及跨帧跟踪 | 相机尚未接入，待实机验证 | 接相机后初始化，核对画面、类别标签及同一物料连续多帧的跟踪结果 |
| 机械臂及喷阀 | 本次未执行动作 | 当前视觉联调保持执行机构禁用 |

更新失败先查看 Mac 终端里的更新输出。下载失败检查板端网络和 Release 附件名；动态链接失败按自检输出补齐对应架构的库；模型认证失败核对工厂资产批次和密钥。离屏自检通过但显示器无首页时，在已登录的板端桌面终端运行第 1 节的启动命令，查看 Qt 输出，再核对 XFCE 自启项与实际登录用户。

内部源码联调、原 pipeline 回归及相机参数说明见 [K8C 视觉联调说明](deploy/k8c/README.md)。
