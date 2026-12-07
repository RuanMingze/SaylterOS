# 虚拟磁盘（Pro 独占）

## 形态

`srv\vdisks\<name>.vdisk` 是稀疏容器文件，挂载后作为 **E:** 使用。
格式与 SlyzFS 完全一致，因为 SlydxFS 就是 SlyzFS 模块的第二个实例：
同源 `src/fs/slyzfs2.slyz3`，不同加载基址（`0x07000000`）与独立堆。

## 命令（仅 root）

```text
vdisk create <name> <MB 8..2048>
vdisk format <name>
vdisk mount <name>
vdisk umount
vdisk status
```

首次使用：

```text
vdisk create data 64
vdisk format data
# 之后 E: 即可用：dir e:\ / mkdir e:\foo
```

重启后不会自动挂载；需要时执行 `vdisk mount data`。

## 容器布局

```text
文件扇区 0          头：SLYXDV01 / 逻辑扇区数 / 位图大小 / 数据起点
文件扇区 1..        已分配块位图（每 bit = 64 扇区 = 32KB）
文件扇区 data_lba+  实际数据块，按需追加
```

- 未分配的块读出为 0，不占空间；
- 写入时置位并立即写回位图扇区；
- 删除虚拟盘文件即可回收全部空间。

## 架构约束

SlyzFS 的磁盘回调在模块内部执行，同一实例不能在自己的回调里读写自己的文件。
SlydxFS 用第二个实例解决重入：E: 的路径操作由 `slyzfs2_bridge.c` 按盘符
`e:` 路由到第二实例，句柄用高位标记区分；容器扇区由第一实例的文件 API
提供，二者全局状态互不共享。

## 边界

- 单盘 8MB..2048MB；同时只挂载一个虚拟盘；
- 不自动挂载，不支持快照/压缩/加密；
- 真·文件级 SlydxFS（独立新格式）留作后续。
