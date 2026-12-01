# Build Directory Rules

本目录是本项目唯一允许使用的固件编译输出目录。

- ESP-IDF 编译请优先使用 `powershell -ExecutionPolicy Bypass -File tools\idf.ps1 build`（或加 `-Target esp32s3`），不要把 `sdkconfig` 或 CMake 产物写到仓库根目录。
- 直接调用 `idf.py` 时，必须通过 `-B build/idf6 -D "SDKCONFIG=build/sdkconfig.idf6"`（ESP32-S3 为 `build/idf6-esp32s3` / `build/sdkconfig.idf6-esp32s3`）将生成文件收口到 `build/` 下；PowerShell 下 `-D` 和 `SDKCONFIG=...` 必须分开。
- 不要在仓库外或源码目录创建额外临时构建目录。
- 本目录除本文件外均为编译产物，不应提交到版本库。
