# TALIH-PD1-lk

面向 学而思 XPad 2023（TALIH-PD1，MT8788 / tb8788p1_64_wifi）的开发与测试用 Little Kernel

本构建仅用于开发与测试：镜像认证和刷写权限校验已关闭，seccfg 只读且不会写回安全配置。请勿用于生产设备或安全启动场景。

## 主要特点

- 修复了原厂 lk 中 fastboot 无法正常启动的问题
- 去除分区校验

## 接下来的计划

- 为 fastboot 添加动态分区操作和 expdb 等分区回读支持

## 注意事项

- 请务必在 MTK Client 等工具中确认该设备 SBC = False 再刷入！
- 刷入前请务必备份原厂 lk 分区！
- 当前 fastboot 并不完善，只能稳定刷写 128MB 以内的分区
- 该 lk 只在 [fumorn/TALIH-PD1-Kernel](https://github.com/fumorn/TALIH-PD1-Kernel) Action #101 构建的内核中测试过，其他内核不保证可用性

## 致谢

- 本项目使用或参考了 [svoboda18/lk](https://github.com/svoboda18/lk) 和 [TheGammaSqueeze/lk-mt6785](https://github.com/TheGammaSqueeze/lk-mt6785) 两个项目的源码
- 感谢 [fumorn](https://github.com/fumorn) 测试早期补丁版lk，以及提供该设备开源内核
