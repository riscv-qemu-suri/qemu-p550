# ESWIN EIC770X / SiFive HiFive Premier P550 QEMU エミュレーション機能 技術設計書

## 1. 概要・目的

### 1.1 背景と目的
本設計書は、QEMU (`qemu-10.1.2`) の `riscv64` `virt` マシンモデルを拡張し、**ESWIN EIC770X SoC** を搭載した **SiFive HiFive Premier P550** ボード環境および **SPI 接続 TPM 2.0（Infineon SLB9670 互換）** をエミュレートする機能（ベースコミット `5bad286b6d815123e04641bc5f4fad67cbd9bc3e`、Linux ブート対応統合コミット `37649f3cd6b6e4b1994be923a6e58aa01cfba16d`、コンソール getty タイムアウト調整コミット `25fd2ccc4034b31adaedcda6648d26a968b3b9f2`）のアーキテクチャと実装詳細を定義する。

本拡張の最大の設計目標は、**実機向けバイナリ（OpenSBI + Keystone Security Monitor + U-Boot + 内蔵 DTB を含む `fw_payload.bin` および `bootloader_ddr5_secboot.bin`）を一切再ビルド・改変することなく、そのまま QEMU 上で起動・検証可能にすること**である。

### 1.2 主要機能
- マシンオプション `-M virt,eic770x=on` による EIC770X / P550 互換モードの動的有効化（`eic770x=off` 時は標準 `virt` マシンと完全互換）。
- SiFive / ESWIN 固有 M-mode CSR（`0x7c0`〜`0x7f2`）のエミュレーションによる初期化時違法命令トラップの回避。
- TCG TPM TIS over SPI デバイス（`tpm-tis-spi`）の新規実装と `swtpm` バックエンド連携。
- DesignWare APB SSI（`dw_spi @ 0x50810000`）コントローラエミュレーションによる QEMU `SSIBus` へのブリッジ（IRQ 91 結線）。
- EIC770X 固有メモリマップ（UART0、BootSPI、SDHCI/eMMC、SYSCRG、Pinctrl、PCIe RC、Display、Non-cached RAM エイリアス等）の優先度付きオーバーレイ配置。
- Linux ブート移行時のゲスト DTB 動的パッチ適用（`eic7700_dtb_patch.c`）。

---

## 2. システム全体構成

### 2.1 ハードウェア・エミュレーション構成図

- **CPU / Hart 構成:** RV64IMAFDCH（4 ハート構成）、M-mode カスタム CSR ハンドラ搭載。
- **割り込みコントローラ:** PLIC ソース数を `96` から `128` へ拡張（`EIC_UART0_IRQ = 96`、`SPI_IRQ = 91` 等を収容）。拡張領域 `0x0c600000`〜`0x0fffffff` はダミー MMIO で吸収。
- **バス・ペリフェラル接続:**
  - `0x50900000`: EIC770X UART0（`serial_hd(0)` 直結、コンソール I/O 占有、prio 1）
  - `0x50810000`: DesignWare SPI（`dw_spi`、IRQ 91）→ QEMU `SSIBus`
    - `CS=0`: `n25q128`（16MiB SPI NOR Flash、`-drive if=mtd` 接続）
    - `CS=1`: `tpm-tis-spi`（SLB9670 互換 TPM2）→ Unix ドメインソケット経由で `swtpm` に接続
  - `0x50450000` / `0x50460000` / `0x70450000`: Generic SDHCI + ESWIN ベンダーレジスタオーバーレイ
  - `0x1000000000` / `0x4000000000` / `0xc000000000`: `dma-noncoherent` ドライバ向け Non-cached RAM エイリアス

### 2.2 ブートシーケンス

1. **ファームウェアロード:**
   - `-bios fw_payload.bin` 指定時は `0x80000000` へ直接ロード。
   - `-bios none` かつ `-drive if=mtd` 指定時は、SPI Flash 先頭の `ESWB` ブートヘッダを解析し、エントリポイントが DRAM ベース（`0x80000000`）を指すレコードのペイロード本体（`+0x200` オフセット以降）を DRAM へ自動展開。
2. **OpenSBI / Keystone Security Monitor (M-mode):**
   - ハート初期化時にカスタム CSR（`0x7c0`〜`0x7f2`）へアクセスするが、QEMU 側ハンドラが正常応答することで通過。
   - `0x50900000`（UART0）をコンソールとして初期化メッセージを出力し、S-mode（`0x80200000`）の U-Boot へ遷移。
3. **U-Boot (S-mode):**
   - `fw_payload.bin` 内蔵の FDT（`Working FDT`）に基づき、`dw_spi @ 0x50810000` と子ノード `slb9670@1`（`tpm_tis_spi`）をプローブし、`swtpm` と通信して `=>` プロンプトへ到達。
4. **Linux カーネル起動（統合パッチ追加フロー）:**
   - `satp` レジスタへの初回書き込み（MMU 有効化）をフックして `eic7700_try_patch_guest_dtb()` が実行され、メモリ上のゲスト DTB に対して `virtio_mmio` 注入・eMMC 設定変更・UART0 IRQ 補正・`bootargs` 付与を行う。
   - Ubuntu 24.04（Linux 6.12）が起動し、`tpm_tis_spi` が `/dev/tpm0` / `/dev/tpmrm0` をプローブする。

---

## 3. 変更ファイル一覧

| ファイルパス | 変更種別 | 概要 |
| :--- | :--- | :--- |
| `include/hw/riscv/virt.h` | 修正 | `eic770x_mode` 状態フラグ、ペリフェラル列挙子、IRQ 番号、PLIC ソース上限（128）の追加 |
| `hw/riscv/virt.c` | 修正 | `eic770x` プロパティ、メモリマップオーバーレイ、`dw_spi`（IRQ 91・`IMR`/`ISR`/`RISR` 対応）・`BootSPI`・`SDHCI`（PIO/SD v2 化）・RAM エイリアス・PLIC 拡張・L2 PMU/BEU ダミー MMIO、単一 UART0 制御（prio 1）、`ESWB` ローダ |
| `hw/riscv/eic7700_dtb_patch.c` | 新規 | （統合パッチ）Linux 起動時のゲスト DTB 動的パッチ（`virtio_mmio` 注入、`dma-ranges` 削除、eMMC PIO 化、UART0 IRQ 96 化、`bootargs` 付与、`systemd.default_device_timeout_sec=600s` 設定等） |
| `hw/riscv/meson.build` | 修正 | （統合パッチ）`eic7700_dtb_patch.c` をビルド対象へ追加 |
| `target/riscv/csr.c` | 修正 | SiFive / ESWIN P550 カスタム M-mode CSR（`0x7c0`〜`0x7f2`）の読み書きハンドラ追加、`write_satp()` への `eic7700_try_patch_guest_dtb()` フック追加 |
| `hw/tpm/tpm_tis_spi.c` | 新規・拡張 | TCG TPM TIS SPI プロトコル（SLB9670 互換）をエミュレートする `SSIPeripheral` デバイス（統合パッチで 32bit/16bit 一括バッファ対応） |
| `hw/sd/sdhci.c` | 修正 | （統合パッチ）SDHCI v4 32-bit SDMA / 64-bit ADMA2 アドレス追従、Auto-CMD23・STOP 制御、デバッグログ追加 |
| `hw/tpm/Kconfig` | 修正 | `CONFIG_TPM_TIS_SPI` シンボルの定義 |
| `hw/tpm/meson.build` | 修正 | `CONFIG_TPM_TIS_SPI` 有効時に `tpm_tis_spi.c` をビルド対象へ追加 |
| `hw/riscv/Kconfig` | 修正 | `SIFIVE_U` 構成に `select TPM_TIS_SPI` を追加 |

---

## 4. 詳細設計

### 4.1 マシン状態・割り込み拡張（`include/hw/riscv/virt.h`）

- **マシン状態フラグ:** `RISCVVirtState` 構造体に `bool eic770x_mode` を追加し、QOM プロパティ `eic770x`（boolean）から設定可能とする。
- **新規メモリマップエントリ:**
  - `VIRT_GPIO` (`0x51600000`, `0x200000`)
  - `VIRT_SPI` (`0x50810000`, `0x4000`)
  - `VIRT_EIC_UART0` (`0x50900000`, `0x10000`)
  - `VIRT_EIC_SYSCRG` (`0x51828000`, `0x10000`)
- **割り込み拡張:**
  - `VIRT_IRQCHIP_NUM_SOURCES` を `96` から `128` に拡張。
  - `GPIO_IRQ = 12`（16本: 12〜27）、`SPI_IRQ = 28`（`eic770x_mode` 時は `91`）、`EIC_UART0_IRQ = 96` を定義。

### 4.2 CPU カスタム CSR ハンドラ（`target/riscv/csr.c`）

OpenSBI および実機ブートコードが M-mode 初期化時にアクセスする SiFive / ESWIN 固有 CSR による違法命令例外（`RISCV_EXCP_ILLEGAL_INST`）を防ぐため、以下の CSR テーブルエントリを追加する。

- **対象アドレス:** `0x7c0` (`mbpm`), `0x7c1` (`mfeaturedisable`), `0x7c2`, `0x7c3`, `0x7c4`, `0x7d0`, `0x7d1`, `0x7f0`, `0x7f1`, `0x7f2`
- **権限チェック (`any_m_mode`):** `env->priv < PRV_M` の場合は違法命令例外を発生させ、M-mode からのアクセスのみ許可する。
- **動作:** 読み出し時は `0` を返し、書き込み時は正常完了（NOP）とする。
- **DTB パッチフック:** `write_satp()` 冒頭で `eic7700_try_patch_guest_dtb(env)` を呼び出し、S-mode 遷移後の DTB 書き換えを一度だけ実行する。

### 4.3 メモリマップおよび優先度（Priority）設計（`hw/riscv/virt.c`）

QEMU `virt` マシンでは、`0x40000000`〜`0x80000000` の広大な領域が標準で `VIRT_PCIE_MMIO`（優先度 `0`）として割り当てられている。EIC770X のペリフェラル群は `0x4f000000`〜`0x70450000` に配置されているため、**`memory_region_add_subregion_overlap(..., prio = 1)`** を用いて `VIRT_PCIE_MMIO` の上位にオーバーレイ配置する。

| ベースアドレス | サイズ | 優先度 | デバイス / リージョン名 | 役割・実装方式 |
| :--- | :--- | :--- | :--- | :--- |
| `0x00104000` | `0x10000` | `1` | `eic770x.pl2_pmu` | Private L2 Cache PMU ダミー MMIO（ゼロ応答） |
| `0x00200000` | `0x6000` | `-1` | `eic770x.bus_blocker` | Die-to-Die バスブロッカ（ゼロ応答） |
| `0x01700000` | `0x4000` | `1` | `eic770x.beu` | SiFive Bus Error Unit ダミー MMIO（hart0..3、ゼロ応答） |
| `0x02010000` | `0x04000000` | `-1` | `eic770x.plic` | EIC7700X PLIC 空間の未実装領域吸収 |
| `0x0c600000` | `0x03a00000` | `0` | `eic770x.plic_ext` | PLIC 拡張コンテキスト領域（OpenSBI Store Fault 回避） |
| `0x4f000000` | `0x800000` | `1` | `eic770x.pcie_config` | PCIe コンフィグ空間（`0xFFFFFFFF` 応答） |
| `0x50000000` | `0x100000` | `1` | `eic770x.pcie_cfg` | PCIe RC CFG（`0x11` = LTSSM L0 状態応答） |
| `0x50200000` | `0x200000` | `1` | `eic770x.display` | Display / VO / HDMI サブシステム（ゼロ応答） |
| `0x50440000` | `0x2000` | `1` | `eic770x.hsp_csr` | HSP SP Top CSR（Linux eMMC プローブ検知用スタブ） |
| `0x50450000` | `0x100` | `0` | `generic-sdhci` (sdhci0) | eMMC コントローラ本体（IRQ 79、`sd-spec-version=2`、`dma` リンク接続） |
| `0x50450100` | `0xff00` | `1` | `eic770x.sdhci0_vnd` | DWC MSHC ベンダーレジスタ（`PHY_PWRGOOD` 等） |
| `0x50460000` | `0x100` | `0` | `generic-sdhci` (sd0) | SD カードコントローラ本体（IRQ 80） |
| `0x50460100` | `0xff00` | `1` | `eic770x.sd0_vnd` | DWC MSHC ベンダーレジスタ |
| `0x50810000` | `0x4000` | `1` | `eic770x.dwspi` | DesignWare APB SSI（`dw_spi`）↔ `SSIBus` ブリッジ（IRQ 91） |
| `0x50900000` | `0x20` | `1` | `serial` (UART0) | `serial_mm_init`（`regshift=2`, IRQ 96, `serial_hd(0)`） |
| `0x50900020` | `0xffe0` | `1` | `eic770x.dwuart_ext` | DW APB UART 拡張レジスタ（`USR=0x06`, `CPR=0x00010f02`, `UCV=0x3430322a`, `CTR=0x44570110`） |
| `0x50920020` | `0xffe0` | `1` | `eic770x.uart2` | UART2 拡張レジスタダミー |
| `0x50a00000` | `0x40000` | `1` | `eic770x.mbox` | Mailbox コントローラ（ゼロ応答） |
| `0x51600000` | `0x1000` | `0` | `sifive.gpio` | GPIO コントローラ |
| `0x51600100` | `0x1fff00` | `1` | `eic770x.pinctrl` | Pinctrl レジスタ群（ゼロ応答） |
| `0x51800000` | `0x8000` | `1` | `eic770x.bootspi` | ESWIN BootSPI コントローラエミュレーション |
| `0x51828000` | `0x10000` | `1` | `eic770x.syscrg` | SYSCRG / CRU / リセット制御（`0xFFFFFFFF` 応答） |
| `0x51b48000` | `0x1000` | `1` | `eic770x.pmp` | プラットフォーム PMP（ゼロ応答） |
| `0x54000000` | `0x4000000` | `1` | `eic770x.pcie_dbi` | PCIe DBI レジスタ（`0x0000` は `0xFFFFFFFF`、他は `0x11`） |
| `0x70450000` | `0x100` | `0` | `generic-sdhci` (sdhci1) | D1 SDHCI 本体（IRQ 81） |
| `0x70450100` | `0x1ff00` | `1` | `eic770x.sdhci1_vnd` | DWC MSHC ベンダーレジスタ |
| `0x1000000000` | `ram_sz` | `1` | `eic770x.ram_alias_64g` | Non-cached RAM エイリアス（64G） |
| `0x4000000000` | `ram_sz` | `1` | `eic770x.ram_alias_256g` | Non-cached RAM エイリアス（256G） |
| `0xc000000000` | `ram_sz` | `1` | `eic770x.ram_alias_768g` | Non-cached RAM エイリアス（768G） |

### 4.4 コンソール UART0 単一化設計（`hw/riscv/virt.c`）

QEMU 標準の `VIRT_UART0`（`0x10000000`）と EIC770X UART0（`0x50900000`）の両方に `serial_hd(0)` を接続すると、ホスト側の標準入力（stdin）が未使用の `0x10000000` 側へ奪われ、U-Boot プロンプトでキー入力を受け付けなくなる。

- `eic770x=on` の場合: `0x10000000` の `serial_mm_init` 呼び出しをスキップし、`0x50900000`（`regshift = 2`）のみを `serial_hd(0)` に接続する。また統合パッチにて優先度を `1` へ変更し、`VIRT_PCIE_MMIO` との競合を確実に回避している。
- `eic770x=off` の場合: 従来通り `0x10000000`（`regshift = 0`）を生成する。

### 4.5 DesignWare APB SSI（`dw_spi @ 0x50810000`）エミュレーション設計

実機 U-Boot および Linux は `spi@50810000` に対して `dw_spi`（DesignWare APB SSI）ドライバをバインドする。QEMU の `SSIBus` に接続された `tpm-tis-spi`（`cs=1`）および `n25q128`（`cs=0`）と通信させるため、`EicDwSpiState` によるレジスタ互換ブリッジを `prio 1` で実装する。

- **主なサポートレジスタ:**
  - `0x00` (`CTRLR0`): `DFS` / `DFS_32`（8bit / 16bit データフレーム幅判定）および `TMOD`（`0`: 送受信、`1`: 送信のみ、`2`: 受信のみ、`3`: EEPROM リード）をデコード。
  - `0x04` (`CTRLR1`): 受信フレーム数（`NDF + 1`）を保持。
  - `0x08` (`SSIENR`): `0` 書き込み時に RX FIFO をクリア。`1` 書き込み時に CS ラインを同期し、`TMOD == 2` の場合は受信クロックを自動生成。
  - `0x10` (`SER`): `SSIENR & 1` と論理積をとり、対象スレーブの `SSI_GPIO_CS`（Active-Low）を駆動。
  - `0x24` (`RXFLR`): 現在の RX FIFO 蓄積ワード数を返却。
  - `0x28` (`SR`): `TF_NOT_FULL (0x02) | TF_EMPT (0x04)` に加え、RX FIFO にデータがある場合は `RF_NOT_EMPT (0x08)` をセット。
  - `0x2c` (`IMR`): 割り込みマスクレジスタ（統合パッチ追加）。
  - `0x30` (`ISR`) / `0x34` (`RISR`): `TXEI (0x01)` および RX FIFO にデータがある場合の `RXFI (0x10)` を返却（`ISR` は `IMR` でマスク）。
  - `0x38`〜`0x48` (`*ICR`): 読み出し時に `eic_dwspi_update_irq()` を再評価。
  - `0x58` (`IDR`) / `0x5c` (`SSI_VERSION_ID`): `0x55100000` / `0x3430312a` を返却。
  - `0x60` (`DR`): 書き込み時に `ssi_transfer(s->bus, byte)` を呼び出して 0ns 同期のフルデュプレックス転送を実行し、受信データを 512 エントリのリングバッファ（`rx_fifo`）へ格納して IRQ を更新。読み出し時に `rx_fifo` からポップし IRQ を更新。

### 4.6 TCG TPM TIS SPI デバイス設計（`hw/tpm/tpm_tis_spi.c`）

QEMU の `SSIPeripheral` を継承した新規デバイス `tpm-tis-spi`（Infineon SLB9670 互換）を実装し、TCG PC Client Platform TPM Profile の SPI フレームフォーマットをデコードして既存の `tpm_tis_common` コア（`tpm_tis_read_data` / `tpm_tis_write_data`）へ中継する。

- **状態遷移マシン (`SpiTpmState`):**
  1. `SPI_TPM_STATE_IDLE`: 先頭バイトの bit 7 から読み書き方向（`is_read`）、bits `[5:0]` から転送バイト長（`xfer_len = (byte & 0x3f) + 1`）を取得。
  2. `SPI_TPM_STATE_ADDR1` → `ADDR2` → `ADDR3`: 24bit アドレス（`0xD4xxxx`）を構築。`ADDR3` 完了時にウェイトステート不要応答（`0x01`）を返却。
  3. `SPI_TPM_STATE_DATA`: `xfer_len` バイト分のデータを読み書き。統合パッチでは 64 バイトの `data_buf` を備え、`FIFO`（`0x024`〜`0x027`）以外の 4 バイト/2 バイトアラインアクセス時は 32bit/16bit 単位で `tpm_tis_read_data()` / `tpm_tis_write_data()` を一括呼び出しする。
- **CS 制御 (`tpm_tis_spi_cs`):** CS 変化時にステートを `SPI_TPM_STATE_IDLE`、インデックスを `0` にリセットする。

### 4.7 BootSPI エミュレーション設計（`0x51800000`）

ESWIN 固有の BootSPI コントローラ（`es_spi` ドライバ）によるプローブ時のハングを回避するため、以下の最低限のステートマシンを提供する。

- `0x18`（ESWIN ステータスレジスタ）の bit 0（`BUSY`）を常に `0` に保ち、転送完了ポーリングを即座に通過させる。
- `0x60`（DR）への JEDEC Read ID コマンド（`0x9f`）に対して Winbond W25Q128 相当の ID（`0xef, 0x60, 0x18`）を返し、ステータスレジスタ読み出し（`0x05` / `0x35` / `0x15`）に対して `0x00`（Ready）を返す。

### 4.8 FDT（デバイスツリー）制御および動的パッチ設計

- **静的 FDT 制御（`hw/riscv/virt.c`）:** `eic770x=on` の場合、`create_fdt_eic770x_peripherals()` の呼び出しをスキップし、`fw_payload.bin` 内蔵 DTB を優先する。
- **Linux 移行時動的 DTB パッチ（`hw/riscv/eic7700_dtb_patch.c`、統合パッチ追加）:**
  - S-mode で `satp` が書き込まれたタイミングで物理メモリ `0x80000000`〜`0x880000000` を走査し、`compatible` に `"eswin,eic7700"` を含む DTB を検出して以下を適用する。
  - `/soc/virtio_mmio@10008000`（IRQ 8）および `/soc/virtio_mmio@10007000`（IRQ 7）ノードの注入。
  - 全ノードからの `dma-ranges` 削除（64-bit ADMA2 で 1:1 物理アドレスを使用するため）。
  - eMMC ノード（`50450000`）から `iommus` を削除し、`compatible = "eswin,emmc-sdhci-5.1"` および `dma-coherent` を設定。
  - UART0 ノード（`50900000`）の `interrupts` を `96` へインプレース修正。
  - `502a0000` / `502c0000` ノードを `status = "disabled"` に設定（シャットダウン時 NULL 参照回避）。
  - `/chosen/bootargs` に `rw console=ttyS0,115200`、`systemd.default_device_timeout_sec=600s`（QEMU 上でシリアルコンソール用 `getty` がデバイス待機タイムアウトにより起動失敗するのを防ぐため）、不要な systemd サービスのマスク指定、および `systemd.unit=multi-user.target` を追記。

---

## 5. 統合パッチ（コミット `37649f3cd` / `25fd2ccc4`）の概要

ベース設計（`5bad286b6`）に対し、Linux カーネル（Ubuntu 24.04 / Linux 6.12）の起動・コンソールログインおよび `tpm_tis_spi` プローブを達成するために統合された変更点は以下の通りである。

1. **ゲスト DTB 動的パッチ導入（`eic7700_dtb_patch.c`, `meson.build`, `csr.c`）:** `write_satp()` フックにより、`virtio_mmio`・eMMC PIO 化・UART0 IRQ 96 補正・`bootargs` 付与を自動適用。
2. **コンソール `getty` 向けタイムアウト調整（`eic7700_dtb_patch.c`、コミット `25fd2ccc4`）:** `bootargs` に `systemd.default_device_timeout_sec=600s` を追加し、シリアルコンソールのログインプロンプトが表示されるように調整。
3. **SDHCI / eMMC 互換性強化（`hw/sd/sdhci.c`, `hw/riscv/virt.c`）:** `sdhci0` の `sd-spec-version` を `2` へ、`capareg` を `0x010032b2` へ変更し、`dma` リンクを接続。SDMA/ADMA2 の 64-bit アドレス追従や Auto-CMD23/STOP 処理を追加。
4. **メモリマップ拡張（`hw/riscv/virt.c`）:** `pl2_pmu`、`beu`、`plic_ext`、`hsp_csr` および 3 つの Non-cached RAM エイリアス（64G/256G/768G）を追加し、UART0 のオーバーレイ優先度を `1` に引き上げ。
5. **`dw_spi` IRQ 91 結線（`hw/riscv/virt.c`）:** `EicDwSpiState` に `irq`（PLIC 91）と `imr` を追加し、`ISR` / `RISR` / `*ICR` / `DR` / `SER` アクセス時に `eic_dwspi_update_irq()` を呼ぶ構成へ拡張。
6. **`tpm_tis_spi` 32bit/16bit 一括転送対応（`hw/tpm/tpm_tis_spi.c`）:** 64 バイトの `data_buf` を追加し、4 バイト / 2 バイト境界アクセス時のデータ整合性を確保。

---

## 6. 起動方法および検証手順

### 6.1 QEMU 起動コマンド例

```bash
# 1. swtpm エミュレータの起動（別プロセスまたはバックグラウンド）
/develop/scripts/swtpm.sh

# 2. EIC770X / HiFive Premier P550 モードでの QEMU 起動
/develop/qemu-p550/qemu-10.1.2/build/qemu-system-riscv64 \
    -m 32g -smp 4 -nographic \
    -M virt,eic770x=on,acpi=off,aia=none \
    -bios /develop/images/fw_payload.bin \
    -drive if=sd,index=0,file=/mnt/emmc.img,format=raw \
    -chardev socket,id=chrtpm,path=/tmp/emulated_tpm/swtpm-sock \
    -tpmdev emulator,id=tpm0,chardev=chrtpm \
    -global tpm-tis-spi.tpmdev=tpm0 \
    -netdev user,id=net0,net=192.168.100.1/24,dhcpstart=192.168.100.128,hostfwd=tcp::9821-:22 \
    -device virtio-net-device,netdev=net0 \
    -fsdev local,id=fsdev0,path=/develop,security_model=none \
    -device virtio-9p-device,fsdev=fsdev0,mount_tag=host
