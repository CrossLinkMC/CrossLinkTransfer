# 切服与控制协议

本页整理自原 README，保留事务和配置内容，并修正旧版本关于额外 LinkTransfer 模组及 runtime ID 的描述。

## 切换事务

operationId 贯穿控制请求和日志。当前 BDS 侧所有切服处理由 LinkBackend 提供。

1. Prewarming：保持源服工作，打开目标连接，重放 RequestNetworkSettings；收到 NetworkSettings 后解码并重签缓存 Login。资源包请求由网关应答。
2. Prepared：记录目标 StartGame 的 ID、维度、位置和模式，向源服请求准备。准备阶段不修改持久化能力，必要输入限制在网关处理。
3. Detached：源服在服务器线程保存并释放玩家，网关屏蔽源服 Disconnect。
4. Binding：切换当前后端、关闭源连接、移除旧实体、清理旧维度队列，按原始顺序释放目标世界包，完成目标初始化。
5. 若维度不同，网关发送带独立 loading ID 的 ChangeDimension。该次确认只属于网关，不直接作为目标服传送门确认；区块请求按目标维度修正，结束后再提交。
6. Committing：目标 LinkBackend 处理加载结束并等待服务器更新，回传实际模式与能力，网关同步客户端状态并结束事务。

源服释放之前失败可保留源服；释放以后无法承诺无损回滚，失败时断开客户端，避免继续半绑定世界。

## ID 与世界状态

目标 StartGame 带有目标 runtime ID，但客户端部分自身请求仍使用初次登录的 ID。两者都要记录，自身动作、背包、初始化及重生按语义映射；不能将 NPC、骑乘或攻击目标任意改成玩家自己。

玩家明确游戏模式与世界默认模式分别缓存。Default(5) 是继承世界模式，不是创造模式；发送模式和背包页签时使用解析后的实际值。

普通后端维度传送与网关跨服维度桥接分开处理。普通加载确认转发给发起服务器；合成加载确认在网关消费。旧 loading ID、旧世界包和旧实体不能泄漏到新后端。

## 控制消息

消息字符串定义在 src/ControlProtocol.hpp：

- crosslink.transfer.request
- crosslink.handoff.prepare
- crosslink.handoff.detach
- crosslink.handoff.bind
- crosslink.handoff.commit
- crosslink.handoff.abort
- crosslink.topology

控制通道采用网关提供的 TCP / JSON Lines，网络处理线程不直接操作 BDS 世界状态。

## 配置约束

身份传递前缀需与 LinkBackend 一致；默认要求目标 agent 在线、禁用客户端区块缓存并拦截原版 Transfer。freezeSourcePlayer 是保留的配置名称，不意味着当前实现会把临时冻结写入玩家存档。
