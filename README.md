<!--
// This file is part of UltraVNC
// https://github.com/ultravnc/UltraVNC
// https://uvnc.com/
//
// SPDX-License-Identifier: GPL-3.0-or-later
//
// SPDX-FileCopyrightText: Copyright (C) 2002-2026 UltraVNC Team Members. All Rights Reserved.
//
-->

# UltraVNC-LAN

UltraVNC-LAN 是从 UltraVNC 派生的 Windows 局域网远程桌面工具。你可以在一台 Windows 电脑上打开多台被控机的桌面，在本机应用和远程窗口之间切换，也可以在这些设备之间复制文本、图片、文件和文件夹。主控端、被控端和离线安装包均提供简体中文和英文。

## 安装和连接

1. 在 Windows 10 或更高版本上运行对应架构的安装包，文件名形如 `UltraVNC-LAN-<版本>-<架构>-Setup.exe`。发起连接的电脑安装 **主控端（Viewer）**，接受连接的电脑安装 **被控端（Server）**。一台电脑可以同时安装两端。
2. 打开被控端设置的 **安全** 页，为 **VNC密码** 点击 **设置/更改** 并保存。被控服务默认随 Windows 启动，系统停在登录界面时也能接受连接。主控端默认在用户登录 Windows 后启动，可以从任务栏通知区域打开。
3. 在主控端选择 **直连**，填入被控机的局域网地址，例如 `192.168.1.20`，点击 **连接** 并完成 VNC 认证。默认使用 TCP `5900`。若被控机改用了其他端口，可以显式填写端口，例如 `192.168.1.20::5901`。

直连需要网络和 Windows 防火墙允许访问被控机的监听端口。被控端默认允许所有来源进入 VNC 认证。在被控端设置的 **规则** 页可以限制允许连接的 IPv4 地址或 CIDR 网段。

## 远程桌面

远程窗口最大化时占满当前显示器的 Windows 工作区，保留本机任务栏。远程画面随窗口尺寸缩放，顶部工具栏可以浮动显示。被控机有多个显示器时，可以从工具栏切换要查看的屏幕。

远程画布获得输入焦点后，鼠标和键盘操作发送到对应的被控机。本机应用获得焦点后，输入由本机 Windows 处理。远程鼠标样式随被控应用变化，例如指向文本时显示文本光标。

## 跨机复制与文件共享

- **文本、图片和富文本**可使用应用的普通复制和粘贴，例如在一台电脑的 VS Code 中复制文本，在另一台电脑的记事本中粘贴。实际可用格式取决于两端的剪贴板能力和目标应用。
- **文件和文件夹**可在资源管理器中多选，右键选择 **共享复制** 或 **共享剪切**。在目标文件夹的空白处右键选择 **共享粘贴到此处**，再选要粘贴的条目。Windows 11 上可以在 **显示更多选项** 中找到这些菜单。共享文件历史最多保留 10 条，每条可以包含多个文件或文件夹。
- **两台被控机之间也能共享**。将它们连接到同一个 Viewer，在源端选取内容，再到目标端粘贴。文件传输开始后，其他设备上的新复制操作不会替换正在传输的任务。使用共享剪切时，目标端确认完成后才会移除源文件。

跨机使用需要两端启用相应的剪贴板或文件共享能力。同一台电脑内部仍可使用 Windows 和应用各自的复制、剪切与粘贴。

## 可选的 Windows 登录

VNC 密码用于连接被控服务。连接后，可以在显示的 Windows 登录界面手动输入被控机的 Windows 账号和密码。也可以让 Viewer 保存这组 Windows 凭据，在连接已配对的被控机时提交。

1. 在被控机安装 Server 时，勾选 **允许已配对的主控端登录 Windows**。安装完成后，从被控机开始菜单打开 **UltraVNC-LAN Windows 登录配对码**。
2. 在 Viewer 中填写被控机的直连地址，打开 **Windows 登录…**，输入首次配对所需的配对码、Windows 账号和密码，点击 **记住**。
3. 点击 **连接**。通过 VNC 认证并核对被控机身份后，如果目标停在 Windows 登录界面，Viewer 会提交已保存的凭据。

Viewer 使用当前 Windows 用户的 DPAPI 加密保存 Windows 登录凭据。可以在同一配置窗口点击 **清除保存**。

## 源码构建和打包

1. 使用 Visual Studio 的 C++ 桌面开发工具和 Windows SDK，按 [vcpkg 清单](vcpkg.json) 配置依赖。
2. 构建 [Viewer](vncviewer/vncviewer.sln) 和 [Server](winvnc/winvnc.sln) 的 Release 版本，同时准备中文资源、资源管理器共享菜单和可选的 Windows 登录组件。
3. 按 [安装脚本](installer/UltraVNC-LAN.iss) 的 `[Files]` 清单整理安装包文件。被控端的桌面捕获 DLL 可通过 [准备脚本](installer/Stage-CaptureDll.ps1) 从指定的上游归档提取。使用 Inno Setup 编译，传入 `/DPayloadDir=<暂存目录的绝对路径>` 和 `/DTargetArch=x64`，32 位包使用 `/DTargetArch=x86`。

## 上游和许可

本项目基于 [UltraVNC](https://github.com/ultravnc/UltraVNC)，按 [GNU GPL v3 或更高版本](LICENSE) 发布。
