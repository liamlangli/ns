# NS Chat

基于纯 Nanoscript + Metal Compute 的端侧 Whisper 语音测试 IM 应用。

## 功能

- **实时录音转写**：支持「按住说话」（超过 0.35 秒松开发送）和「点击开始 / 再点结束」，也支持键盘 `Space` 快捷录音，录音时显示实时 24 段音量波形与计时。
- **语音气泡回放**：每条语音气泡支持点击播放 / 停止，下方显示 Whisper 识别文字与性能耗时（`Mel / Enc / Dec / tok/s`）。
- **模型切换**：点击顶部模型标签可在 `Small Q4`、`Small Q8`、`Small F32`、`Turbo F16` 间切换。
- **语言切换**：支持 `中文`、`EN`、`Auto`。
- **快速测试**：底部提供 `导入WAV`、`测中文`、`测英文`、`清空`。

## 模型下载与量化

仓库不保存任何模型权重或 `tokenizer.json`（均在 `.gitignore` 中忽略）。需要时按以下链接下载并离线量化：

```sh
# 1. 下载 openai/whisper-small（推荐手机端“甜点档”）
mkdir -p bin/whisper_small
curl -L -o bin/whisper_small/config.json \
  https://huggingface.co/openai/whisper-small/resolve/main/config.json
curl -L -o bin/whisper_small/tokenizer.json \
  https://huggingface.co/openai/whisper-small/resolve/main/tokenizer.json
curl -L -o bin/whisper_small/model.safetensors \
  https://huggingface.co/openai/whisper-small/resolve/main/model.safetensors

# 2. 离线量化为 4-bit（922 MB -> ~135 MB）
python3 scripts/quantize_whisper.py --bits 4 \
  bin/whisper_small/model.safetensors \
  bin/whisper_small/model_q4.safetensors
```

可选：`openai/whisper-large-v3-turbo`（1.62 GB F16）链接：
- `https://huggingface.co/openai/whisper-large-v3-turbo/resolve/main/model.safetensors`
- `https://huggingface.co/openai/whisper-large-v3-turbo/resolve/main/tokenizer.json`

## 模型路径

默认自动查找（支持从仓库根目录或 `nscode/ns_chat` 目录启动）：

- `assets/model_q4.safetensors` + `assets/tokenizer.json`（iOS 内置打包时优先）
- `bin/whisper_small/model_q4.safetensors` + `bin/whisper_small/tokenizer.json`
- `bin/whisper_small/model.safetensors` + `bin/whisper_small/tokenizer.json`
- `bin/whisper_v3_turbo/model.safetensors` + `bin/whisper_v3_turbo/tokenizer.json`

如需把模型打进 iOS 包，构建 Xcode 工程前临时拷到 `nscode/ns_chat/assets/`（已被 `.gitignore` 忽略），装完后可删除。

## 构建与运行

```sh
# macOS 原生构建
./bin/ns build nscode/ns_chat

# 启动 GUI 应用
open nscode/ns_chat/bin/ns_chat.app

# 无头自测（验证模型加载 + 中英文识别）
NS_CHAT_SELF_TEST=1 ./nscode/ns_chat/bin/ns_chat.app/Contents/MacOS/ns_chat

# 生成 iOS Xcode 工程
./bin/ns project nscode/ns_chat
open nscode/ns_chat/bin/ns-chat.xcodeproj
```
