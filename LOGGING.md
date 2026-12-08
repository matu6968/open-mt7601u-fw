# Firmware diagnostics

The 4 KiB log ring starts at ILM `0xd000`. Its four little-endian header
words give the magic, total bytes written, total overwritten bytes, and
capacity. Data starts at `0xd010`. Read it with the existing EP0
`0x20` / `0x23` memory-read interface. A live collector should read deltas
between coherent header snapshots and detect gaps when the ring wraps.

The quiet image uses magic `0x4d544447` and version-1 binary records.
`python3 tools/decode_evidence.py capture.bin` decodes an uninterrupted
capture from cursor zero. The verbose image uses `0x4d544c47` and writes its
text directly into the SRAM ring. Messages in the table below without a
production event exist only in the verbose image.

Both images record `Firmware ready: COM_REG0=1, USB reads=1` when they publish
the Linux readiness mailbox. This follows USB, FCE, and DMA initialization
and the first served EP0 register read. The quiet image encodes it as
runtime event 5.

The reference is IMILAB ILM SHA-256
`37423fb94e00d2df59ae43f5fe2e99261ab851bf4965595e223e9cecbb3f267e`.
Addresses are ILM addresses verified against the NDS32 disassembly.

| Message | Stock string | Stock print call | Production event |
| --- | --- | --- | --- |
| BSP Init done. | `0xc764` | `0x3a84` | BSP register setup completed |
| ResumeIRQ | `0xc7d0` | `0x58ee` | Foreground observed USB reset/resume event count advancing |
| Suspend! | `0xc7dc` | `0x5966` | Foreground observed USB suspend event count advancing |
| Unknown command | `0xc3d0` | `0x2502` | Unsupported MCU command ID and length, up to eight per boot |
| reset FCE | `0xc81c` | `0x5f98` | Stock reset-to-ROM path only. The native firmware's ring initialization and USB reset handler do not perform that FCE reset. |
| `=====(-)=====` banner, Firmware on, WIFI/Bt Firmware Version, CPU clock | `0xc6a8`-`0xc73c` | `bsp_init` `0x39ac` | Start of `mt7601u_boot_init`. Prints the native build date (`__DATE__`/`__TIME__`, honoring `SOURCE_DATE_EPOCH`), the COM_REG1 identity `0x494e4450` as the WIFI version (stock prints its release ID `0x02097641` from `0xca80`, which its FUN_SET selector 7 also returns), the `Vers` footer's build/version word as the Bt version (stock prints its own `Vers` word `0x01007640` on this line, not Bluetooth data), and the fixed 40 MHz clock that stock also hard-codes |
| Tick/Hz | `0xc7b0` | `0x4a62` | `mt7601u_boot_init`, just before the SYS+0x410 timer write the line describes |
| WLAN Setting | `0xc750` | `bsp_init` | End of `mt7601u_boot_init`. Prints SYS+0x80 |
| Start Kernel | `0xc848` | `0x6480` | After `independent: ready`, before the foreground task starts |
| +++ MCU ISR | `0xc858` | `0x6bf6` | An interrupt with no USB source (SYS status bit 2 clear). The IRQ latches the status, and the foreground loop prints it once per observed batch |
| LedNo, LedCtrl | `0xc2cc` | `0x170c` | Each LED command entry, before validation |
| CmdInfo.Reg, CmdInfo.Field.Cmd_Type | `0xc390`, `0xc3b0` | `0x2368`, `0x2386` | Every MCU command while the trace level is nonzero. Set it with FUN_SET (command 1) function 4, value 0..3 (larger values saturate at 3), as in stock |
| Feature Enable, host state 0/1 | `0xc320`-`0xc358` | `0x1dde`-`0x1e5c` | WoW feature command (24), before option validation |
| wow  Config Type | `0xc378` | `0x1f46` | WoW config command (21) |
| Enable USB remote capability BIT17, 0x238/0x1200 | `0xc580`, `0xc5a8` | `0x35f2`, `0x3642` | Magic-packet USB wake in `mt7601u_wow_receive` |
| buffer[1]..buffer[6] | `0xc93c`-`0xc98c` | `0xb3ea`-`0xb42a` | Power-saving command (20) function `0x34`: the advanced power-saving parameters after normalization |
| stop advanced power-saving | `0xc99c` | `0xb48c` | Power-saving command (20) function `0x35` |
| power: sleep mode=, power: wake | none | none | Native: around each MCU sleep, from a command or while USB is suspended. The wake line gives the SYS+0x25c bits the interrupt path saw and USB+0x630 |
| power: deep xtal=, pll= | none | none | Native: after a mode 5 sleep, polls until the crystal and PLL were ready. 2001 and 3001 mean that the wait gave up |
| power: sleep skipped | none | none | Native: the host returned between the decision to sleep for USB suspend and the sleep |
| power: bus active | none | none | Native: start-of-frame packets ended a USB suspend before a sleep |
| power: host back | none | none | Native: a host request, bus reset or active bus ended a USB suspend |
| MessageToMe, BMC, DtimCnt, Dtim | `0xc4b8` | `0x2e64` | Advanced power saving, TIM mode: each beacon TIM from our BSS. The AID comes from WoW config type 2 |
| [Beacon U2M wakeup] | `0xc424` | `0x2a24` | TIM mode: the beacon announces unicast traffic for us while RX is routed to the MCU; a PM=0 null frame follows |
| SendNullFrame, apiQU_Dequeue fail! | `0xc4e8`, `0xc698` | `0x346a` | A null frame found the CPU TX ring busy and was dropped |
| IcvErr, MicErr | `0xc40c`, `0xc418` | `0x27e8`, `0x27fa` | TIM mode: a routed frame with an ICV or MIC error was dropped |
| WPAInstallPairwiseKey : (EncrypType-N) Not support | `0xc208`, `0xc29c` | `0x82c` | WoW config type 2 with an encryption type other than 4 (TKIP) or 6 (AES). Key bytes are never logged |
| no data +++, Not descrypted, +++HTC, LLC not match | `0xc5c4`, `0xc5d4`, `0xc5f8`, `0xc610` | `0x3682`, `0x36e0`, `0x37c2`, `0x387c` | WoW data frame routed to the MCU that rekey skips: no-data subtype, protected but not decrypted, HT control, or a non-RFC 1042 LLC header |
| EAPOL KEY +++ | `0xc664` | `0x3984` | An EAPOL-Key frame from the AP during WoW |
| PeerPairMsg1Action | `0xc270` | `0x1042` | 4-way message 1: the AP renews the PTK. Wakes the host if WoW config type 1 bit 9 is set |
| WPAInstallSharedKey, CipherAlg, BssIdx, KeyIdx | `0xc1dc`, `0xc288` | `0x0744` | A new GTK from group message 1 written to the hardware key table |
| ERROR: GTK Key length too short | `0xc22c` | `0x08f6` | RSN GTK KDE shorter than 16 bytes |
| STAFindCipherAlgorithm cipher, keyIdx | `0xc3f0`, `0xc478` | `0x27b8` | Group message 2 is about to be sent; cipher 0 means unprotected |
| PeerGroupMsg1Action, apiQU_Dequeue fail | `0xc254`, `0xc2b4` | `0x0f34` | Group message 2 found the CPU TX ring busy and was dropped |

The USB mailbox preserves operation, stage, and address metadata. Values from
the pairwise and shared key tables, IV/EIV, and associated attributes are
masked in snapshots. USB SETUP value and raw trap registers are outside the
logged metadata.
