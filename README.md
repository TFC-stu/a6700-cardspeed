# a6700-cardspeed — SD 卡速准入限制解除（Pilot 模块）

Sony ILCE-6700（固件 2.00）的 Pilot 模块：解除机身的 SD 卡速准入检查，
让 V30 级卡也能录 XAVC S-I All-Intra 等高码率格式。

## 原理

`libmpr.so` 的 `RateCheck::GetMediaTransferRateInh`（文件偏移 `0x0E3F0C`）
是全库唯一的卡速判定入口。模块将入口 5 条指令（20 字节）替换为
`*ok = 1; *inhBit = 0; return 0;`——所有格式的卡速检查永远通过：

```asm
; 原厂（20 字节）
0x0E3F0C: sub  sp, sp, #0x280          ; D10A03FF
0x0E3F10: uxtb w0, w0                  ; 53001C00
0x0E3F14: sub  w4, w0, #0x41           ; 51010404
0x0E3F18: stp  x29, x30, [sp, #-0x40]! ; A9BC7BFD
0x0E3F1C: uxtb w4, w4                  ; 53001C84

; 补丁后
0x0E3F0C: mov  w4, #1      ; 52800024  *ok = 1
0x0E3F10: strb w4, [x2]    ; 39000044
0x0E3F14: str  wzr, [x3]   ; B900007F  *inhBit = 0
0x0E3F18: mov  w0, #0      ; 52800000  return 0
0x0E3F1C: ret              ; D65F03C0
```

补丁依据：FireHydrant `bypass_sd_limit` 研究（实机验证 V30 卡可录 XAVC S-I All-Intra）。

## 安全设计

1. **写前逐字节核对原厂 20 字节**，不匹配立即拒绝（防固件错位/版本不符）
2. **幂等**：已打过补丁则跳过
3. 全程 freestanding（裸系统调用，不依赖 libc），无 ABI 兼容问题
4. 写后回读校验 + 指令/数据缓存刷新

## 安装

```
SD:/pilot/pilot_cardspeed.so
```

`modules.json` 加入 `pilot_cardspeed.so`（建议放**最后**），重启相机。
配置无持久化、无菜单项——静默工作。从 `modules.json` 移除后下次开机完全恢复原厂行为。

## 风险声明

⚠️ **补丁生效后所有格式不再有卡速保护**：卡速不足时录制会丢缓冲甚至
CP 死机（需拔电池恢复）。请按实际卡速选择码率，重要拍摄用 V60/V90 卡。

⚠️ 仅适用 **Sony ILCE-6700 固件 2.00**。刷写前自行备份，风险自负。

## License

MIT（与 Pilot 模块生态一致）
