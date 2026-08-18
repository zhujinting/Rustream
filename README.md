# Rustream Demo

本仓库是一个基于 Windows + D3D11 + oneVPL/QSV 的采集、编码、传输、解码与显示 Demo。

## 组件说明

- GameTest: 发送端（Sender）
  - 负责桌面采集、硬件编码，并通过 UDP 发送码流。
- GameTestReceiver: 接收端（Receiver）
  - 负责 UDP 接收、解码、渲染显示。
- DecodeTool: 离线解码工具
  - 用于读取本地码流文件进行解码与显示，便于独立验证解码链路。
- GameLoopTest: 本地回环压力测试
  - 在同一进程内串联采集/编码/解码/显示，便于观察端到端时延与稳定性。

## GameTest 与 GameTestReceiver 的配套关系

GameTest 和 GameTestReceiver 是一对收发端程序，建议配套运行：

1. 先启动 GameTestReceiver，监听 UDP 端口。
2. 再启动 GameTest，向目标地址发送编码数据。

默认配置下，可通过环境变量进行对接：

- 发送目标: `GAMETEST_UDP_TARGET`，格式 `IP:PORT`
- 接收监听: `GAMETEST_RX_BIND`，格式 `IP:PORT`

仓库内的 `run_demo.bat` 已给出本机回环示例：

- `GAMETEST_RX_BIND=0.0.0.0:5000`
- `GAMETEST_UDP_TARGET=127.0.0.1:5000`

## 快速开始

### 1) 构建 Sender + Receiver

可直接运行：

```bat
build_gametest.bat
```

该脚本会依次编译：

- `GameTest\GameTest.vcxproj` (Release x64)
- `GameTestReceiver\GameTestReceiver.vcxproj` (Release x64)

也可以仅编译接收端：

```bat
build_receiver.bat
```

### 2) 运行配套 Demo

```bat
run_demo.bat
```

脚本行为：

1. 启动 `GameTestReceiver\x64\Release\GameTestReceiver.exe`
2. 等待约 2 秒
3. 启动 `GameTest\x64\Release\GameTest.exe`

## DecodeTool 用法

### 构建

```bat
build_decodetool.bat
```

### 运行

DecodeTool 接收一个输入文件路径参数（例如 `.av1` 码流文件）：

```bat
DecodeTool\x64\Release\DecodeTool.exe C:\path\to\capture.av1
```

说明：

- 工具会创建窗口显示解码后的画面。
- 日志输出会写入 `DecodeTool\decode_run.log`。
- 如果未传参数，会使用代码中的默认路径（通常需要按你的本地路径修改）。

## GameLoopTest 用法

### 构建

仓库中未提供单独 bat，可直接使用 MSBuild：

```bat
"C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" GameLoopTest\GameLoopTest.vcxproj /p:Configuration=Release /p:Platform=x64
```

### 运行

```bat
GameLoopTest\x64\Release\GameLoopTest.exe
```

说明：

- 该程序不依赖命令行参数。
- 运行后会创建窗口并持续执行采集->编码->解码->显示流程。
- 控制台会输出每帧耗时统计（capture/convert/encode/decode/render/total）。

## 额外说明

- 推荐在支持 Intel QSV/oneVPL 的环境中运行。
- 若启动失败，请先确认 VS2022 C++ 运行环境、驱动和 oneVPL 相关依赖可用。
- 端口冲突时可修改 `GAMETEST_RX_BIND` 与 `GAMETEST_UDP_TARGET`。
