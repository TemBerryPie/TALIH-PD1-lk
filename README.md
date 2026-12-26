# TALIH-PD1-lk

面向 学而思 XPad 2023（TALIH-PD1，MT8788 / tb8788p1_64_wifi）的开发与测试用 Little Kernel

本构建仅用于开发与测试：镜像认证和刷写权限校验已关闭，seccfg 只读且不会写回安全配置。请勿用于生产设备或安全启动场景。

## 主要特点

- 修复了原厂 lk 中 fastboot 无法正常启动的问题，去除分区校验
- 不用进 fastbootd 就能直接刷写和擦除 `super` 里的动态分区（比如 `system`），大镜像自动分包，空间不够会自动扩容；实测可直接刷写 3GB 以上的 `system` 镜像
- 支持在 fastboot 里直接管理动态分区：创建（`fastboot create-logical-partition 名称 大小`）、调整大小（`fastboot resize-logical-partition 名称 大小`）、删除（`fastboot delete-logical-partition 名称`）
- 支持 `fastboot fetch` 把分区内容拉回电脑，最实用的是直接抓取 `expdb` 内核崩溃/死机日志（例如 `fastboot fetch expdb expdb.bin`），不开机时也能先取日志排错，也可以备份分区镜像

## 注意事项

- 请务必在 MTK Client 等工具中确认该设备 SBC = False 再刷入！
- 刷入前请务必备份原厂 lk 分区！
- 创建、调整、删除动态分区会直接改动 `super` 分区表，请勿误删或缩小正在使用的系统分区，操作前建议备份重要数据
- 该 lk 只在 [fumorn/TALIH-PD1-Kernel](https://github.com/fumorn/TALIH-PD1-Kernel) Action #101 构建的内核中测试过，其他内核不保证可用性

## 致谢

- 本项目使用或参考了 [svoboda18/lk](https://github.com/svoboda18/lk) 和 [TheGammaSqueeze/lk-mt6785](https://github.com/TheGammaSqueeze/lk-mt6785) 两个项目的源码
- 感谢 [fumorn](https://github.com/fumorn) 测试早期补丁版lk，以及提供该设备开源内核
