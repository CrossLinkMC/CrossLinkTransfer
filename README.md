# CrossLinkTransfer

[CrossLink](https://github.com/CrossLinkMC/CrossLink) 的网关侧切服插件，通过预热目标后端和重放登录，在保留客户端网关连接的情况下切换服务器。BDS 侧配套 [LinkBackend](https://github.com/CrossLinkMC/LinkBackend)，无需额外 LinkTransfer 模组。

## 组成与完成度

- `src/Handoff.*`：预热、准备、释放、绑定、加载确认与提交。
- `src/Interceptors.*`：登录缓存、资源包应答、玩家 ID 映射与流量管线。
- `src/TransferSession.*`：世界包队列、实体清理、游戏模式/背包同步和维度加载。
- `manifest.json`：网关原生插件声明；`config.example.json`：配置模板。

当前为 **Windows x64 / 协议 2225 的预览版**。进服、往返切服、背包、默认游戏模式、下界以及下界返回大厅已在配套环境实测；复杂资源包、多人高并发、公网/NAT和异常恢复仍需进一步验证。源服释放后不保证无损回滚。

## 使用

组合预发布 ZIP 仅在 [CrossLink Releases](https://github.com/CrossLinkMC/CrossLink/releases) 提供。

将包内完整的 `CrossLinkTransfer/` 复制到网关 `plugins/CrossLinkTransfer/`；不要放入 BDS 的 `mods/`。所有后端安装 LinkBackend，配置相同控制令牌和唯一服务器 ID，再在 BDS 执行：

```text
cltransfer <玩家选择器> <服务器标签>
cltransfer @s survival
cltransfer @a lobby
```

首次启动时生成 `plugins/CrossLinkTransfer/config/config.json`。完整网关与后端配置见 CrossLink 首页。

| 配置 | 用途 |
| --- | --- |
| xuidCarrierPrefix / deviceCarrierPrefix | 与 LinkBackend 一致的身份传递前缀 |
| prewarmTimeoutSeconds / agentTimeoutSeconds / bindTimeoutSeconds | 各阶段超时 |
| requireTargetAgent | 默认要求目标 LinkBackend 已连接 |
| freezeSourcePlayer | 保留配置名；准备阶段不再向存档持久化临时能力冻结 |
| forceDisableClientCache | 禁止跨服重放区块 blob 缓存 |
| blockVanillaTransfer | 拦截会让客户端重连的原版 Transfer |

各服各自保存玩家数据；本插件不提供经济、背包或存档的跨服共享。资源包不一致的组合不保证可用。

## Release 编译

需要 Windows x64、xmake 3.x、支持 C++23 的 MSVC 工具链和已构建的 CrossLink；三个仓库并排放置。

```powershell
Set-Location ../CrossLink
xmake f -p windows -a x64 -m release -y --build_plugins=n --build_tests=n
xmake -y

Set-Location ../CrossLinkTransfer
xmake f -p windows -a x64 -m release -y --crosslink_dir=../CrossLink
xmake -y
```

产物为 `build/windows/x64/release/CrossLinkTransfer.dll`，并自动复制到网关 `plugins/CrossLinkTransfer/`。可用 `--install_dir=路径` 指定安装位置。核心和插件应一起更新；Release 中可保留 PDB 符号。

## 依赖与贡献

直接依赖 CrossLink 公共 C++ API、nlohmann_json（MIT）和 Windows 系统库；不直接链接预生成协议库。切服流程参考作者的 [meshgate](https://github.com/xianyubb/meshgate) 前期实现，第三方代码与许可说明见 CrossLink 的 `docs/THIRD_PARTY.md`。

欢迎提交附版本信息、复现步骤与脱敏日志的 Issue / PR。修改包顺序或状态机时请提供回归场景，不要提交服务器令牌、密钥或存档。本项目沿用 MIT 许可声明，依赖遵循各自许可证。

更多：[切服与配置说明](docs/HANDOFF.md) · [更新日志](docs/CHANGELOG.md)。
