# 复制为 test-env.local.ps1，填写本机及远程测试环境后点源执行。不要提交本地配置。
# SSH 别名应在用户自己的 OpenSSH config 中配置 HostName、User 和身份文件，并正常校验主机密钥。
$env:GPU_SSH_HOST = 'gpu-test-vm'
# 必须与 SSH config 中为此别名设置的实际普通账号一致。
$env:GPU_SSH_USER = 'example-user'
# Windows 上合法获取的指定驱动 ZIP 的完整绝对路径。
$env:GPU_LOCAL_DRIVER_ASSET = 'C:/gpu-test-assets/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip'
# 远程麒麟普通用户可读的同一资源的绝对路径（替换 example-user）。
$env:GPU_DRIVER_ASSET = '/home/example-user/gpu-test-assets/JM9_1.7.4-driver-kos-desktop-release-x86_64.zip'
# 可选，使用隔离 SDK 或非默认 X11 桌面时按实际环境配置。
# $env:GPU_QT_SDK_ROOT = '/home/example-user/gpu-sdk/root'
# $env:GPU_TEST_DISPLAY = ':0'
# $env:GPU_TEST_XAUTHORITY = '/home/example-user/.Xauthority'
# GPU_TEST_DBUS_ADDRESS 默认从远端真实 UID 派生，无需在本机设置。
