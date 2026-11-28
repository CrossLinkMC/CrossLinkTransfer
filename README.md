# CrossLinkTransfer

CrossLink 网关的**无缝跨服传送插件**。它是 `CrossLink` 独立程序的一个 DLL 插件，通过网关暴露的稳定 C++ API 完成跨服跳转；网关本体只负责协议包转发，不含任何业务逻辑。

## 在整体架构中的位置

```
Bedrock 客户端 ──NetherNet── CrossLink 网关 ──NetherNet── 大厅 BDS
                              │  └──NetherNet── 子服 BDS（切换时替换）
                              │
                              ├── CrossLinkTransfer.dll   ← 本仓库（网关侧插件）
                              │
                              └── TCP / JSON Lines 控制通道
                                        │
                        LinkBackend（LeviLamina 主插件，导出接口）
                                        │
                        LinkTransfer（依赖主插件的 LL 业务插件）
```

跨服被拆成两半：本插件是**网关侧**（预热目标后端、重放登录、桥接维度加载、提交或回滚），BDS 侧由 `LinkBackend` + `LinkTransfer` 两个 LeviLamina 插件负责（冻结玩家、保存并释放、恢复状态）。

## 切换事务

`operationId` 贯穿每一步，两侧都按 `(xuid, operationId)` 幂等处理。

1. **Prewarming** — 收到 `crosslink.transfer.request` 后，在**不改变当前后端**的前提下打开目标服连接，重放客户端缓存的 `RequestNetworkSettings`；目标回 `NetworkSettings` 后重放重新签名的 `Login`；`ResourcePacksInfo` / `ResourcePackStack` 由插件代客户端应答，避免二次下载。
2. **Prepared** — 收到目标的 `StartGame`，记录目标 runtime id / 维度 / 游戏模式，并请源服 agent `handoff.prepare` 冻结玩家。
3. **Detached** — 源服 agent `handoff.detach` 保存并释放玩家。
4. **Binding** — 目标 leg 变为当前后端，关闭源 leg；若目标维度与客户端当前维度不同，先发合成的 `ChangeDimension`，等客户端 `ServerboundLoadingScreen` 起止配对；随后把目标的 `StartGame` 交给客户端、回 `SetLocalPlayerAsInitialized`、重放客户端初始化包、补发合成的 `ServerboundLoadingScreen(End)`，并同步游戏模式与背包页签。
5. **Committing / Completed** — 释放被暂缓的包，通知目标 agent `handoff.commit`。

任一步失败都会 `handoff.abort` 回滚：关闭目标 leg、保留源服为当前后端、清空暂缓队列。若失败发生在源服已释放玩家之后，则只能断开客户端，绝不双写玩家数据。

## runtime id 稳定性

客户端只认它第一次登录时看到的 runtime id，而每个后端各自分配自己的。`RuntimeIdInterceptor` 在两个方向上按会话级映射改写所有携带本地玩家 runtime id 的包（含 `Respawn`），因此跨服后玩家自己的实体不会漂移。

## 构建

需要已经构建好的 CrossLink（本插件链接它的 `crosslink_core` 导入库，只包含 `include/` 下的公共头，看不到底层协议库）：

```powershell
cd ..\CrossLink
xmake f -a x64 -m release -p windows -y
xmake -y

cd ..\CrossLinkTransfer
xmake f -a x64 -m release -p windows -y --crosslink_dir=../CrossLink
xmake -y
```

构建产物会自动安装到 `<crosslink_dir>/plugins/CrossLinkTransfer/`（`manifest.json` + DLL + 示例配置），可用 `--install_dir=<path>` 改变位置。

## 配置

首次启用时在 `plugins/CrossLinkTransfer/config/config.json` 生成默认值，字段见 [config.example.json](config.example.json)：

| 字段 | 说明 |
| --- | --- |
| `xuidCarrierPrefix` / `deviceCarrierPrefix` | 写入 Login 客户端属性、供 BDS 侧受信 agent 读回已验证 XUID 的前缀 |
| `prewarmTimeoutSeconds` / `agentTimeoutSeconds` / `bindTimeoutSeconds` | 各阶段超时，超时即回滚 |
| `requireTargetAgent` | 目标服没有 agent 时拒绝跨服（否则无人冻结/恢复玩家） |
| `freezeSourcePlayer` | 切换前是否要求源服冻结玩家 |
| `forceDisableClientCache` | 告知后端客户端无区块 blob 缓存 |
| `blockVanillaTransfer` | 吞掉 `TransferPacket`，它会迫使客户端重连 |

## 控制通道消息

kind 定义在 [src/ControlProtocol.hpp](src/ControlProtocol.hpp)，与 BDS 侧插件共用同一套字符串：`crosslink.transfer.request`、`crosslink.handoff.prepare`、`crosslink.handoff.detach`、`crosslink.handoff.bind`、`crosslink.handoff.commit`、`crosslink.handoff.abort`、`crosslink.topology`。

## 许可证

MIT。
