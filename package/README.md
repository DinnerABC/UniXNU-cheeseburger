# cheeseburger device package

- `BoardRuntime/`：当前板级运行时，含 UFS、Data、日志、CPU/平台、显示、触摸、按键与 A540 集成。
- `Userland/`：当前 NativeAdreno / NativeMetal540 用户态实现与插件。

官方组装器将本设备 `package/` 映射为构建树的 `kits/cheeseburger`；主框架自身的 UEFI `package/` 是另一模块。不要为目录统一改名运行时类或将两者合并。

`BoardRuntime/sheng/` 保存固定上游参考与复用源码；构建选择由板级 recipe 显式控制，不能以目录中存在 A740 源码推断本板运行 A740 硬件代码。

来源与当前构建边界见 [BUILD_INPUTS.md](../docs/BUILD_INPUTS.md) 和 [P21_BUILD_AND_BOOT_GUIDE.md](../docs/P21_BUILD_AND_BOOT_GUIDE.md)。新整理配方未经过构建或实机验证，根 guard 保留。
