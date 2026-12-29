/*
 * Copyright (c) 2026, Realtek Semiconductor Corp.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * TF-M BL2 platform boot for RTL8720F, ported from amebag2.
 * RSIP MMU: ID0 = ROM, ID1 = NP, ID2 = AP, ID3 = secure image.
 */

#include <ameba_soc.h>
#include <boot_security_km55tz.h>
#include <bootloader_km55tz.h>

#include <sysflash/sysflash.h>

#include <stdbool.h>
#include <string.h>

#include "bootutil/bootutil.h"

#ifdef BL2
#include "region_defs.h"	/* S_CODE_START, S_IMAGE_PRIMARY_PARTITION_OFFSET */
#endif

/* Defined in bootloader_km55tz.c, which declares them in no header. */
extern int BOOT_PSRAM_Init(void);
extern int BOOT_Data_Flash_Init(void);
extern void BOOT_ReasonSet(void);
extern void BOOT_Log_Init(void);
extern void BOOT_Pad_Ctrl(void);
extern void BOOT_SCBConfig_HP(void);
extern void BOOT_Enable_NP(u32 np_valid);
extern void Peripheral_Reset(void);

/* RSIP builds read each image's IV and RSIPConfig from protected TLVs: NS slot
 * IV1 / key group 1, secure image IV3 / key group 0. As in the SDK loader the
 * RSIP mode is the manifest's (boot_otf.c); only IMG1 is checked against OTP,
 * by the ROM. Other builds refuse a chip with RSIP on in OTP.
 */
#ifdef AMEBA_RSIP_IV_TYPE_IN_TLV
#define BOOT_RSIP_IV_TLV AMEBA_RSIP_IV_TYPE_IN_TLV
#define BOOT_RSIP_CFG_TLV AMEBA_RSIP_CFG_TYPE_IN_TLV
#endif

#define BOOT_RSIP_CFG_NONE 0xFF

static const u32 ImagePattern[2] = {
	0x35393138,
	0x31313738,
};

static int BOOT_RSIP_Load_Image(uint8_t id, struct image_header *hdr)
{
	const struct flash_area *fap = NULL;
	int rc;

	rc = flash_area_open(id, &fap);
	if (rc != 0) {
		return rc;
	}

	rc = flash_area_read(fap, 0, hdr, sizeof(*hdr));
	flash_area_close(fap);

	return rc;
}

#ifdef BOOT_RSIP_IV_TLV
/* End of KM55TZ_IMG3_XIP. The ROM symbol __km4tz_img3_text_end__ (0x11000000)
 * would cover the physical flash window and break plain reads there.
 */
#define BOOT_IMG3_XIP_END 0x01000000

#define BOOT_GCM_TAG_HDR_SIZE 0x20
/* PrependHeader of axf2bin: img2sign pattern (big endian), size (LE), addr, rsvd */
static const uint8_t BOOT_GCM_TAG_MAGIC[8] = {0x38, 0x31, 0x39, 0x35, 0x38, 0x37, 0x31, 0x31};

/* Only protected TLVs are covered by the signature */
static bool BOOT_RSIP_Read_TLV(const struct flash_area *fap, const struct image_header *hdr,
							   uint16_t type, uint8_t *buf, uint16_t size)
{
	struct image_tlv_iter it = {0};
	uint32_t off;
	uint16_t len;

	return (bootutil_tlv_iter_begin(&it, hdr, fap, type, true) == 0) &&
		   (bootutil_tlv_iter_next(&it, &off, &len, NULL) == 0) && (len == size) &&
		   (flash_area_read(fap, off, buf, size) == 0);
}

/* With RSIP on, set the image's IV into RSIP IV slot iv_idx and return its
 * RSIPConfig; an image without them is plaintext and is refused.
 */
static u8 BOOT_RSIP_Load_Config(uint8_t id, const struct image_header *hdr, u32 iv_idx,
								const char *name)
{
	const struct flash_area *fap = NULL;
	uint8_t iv[8];
	uint8_t cfg = BOOT_RSIP_CFG_NONE;
	bool found = false;

	if (SYSCFG_OTP_RSIPEn() != TRUE) {
		return cfg;
	}

	if (flash_area_open(id, &fap) == 0) {
		found = BOOT_RSIP_Read_TLV(fap, hdr, BOOT_RSIP_IV_TLV, iv, sizeof(iv)) &&
				BOOT_RSIP_Read_TLV(fap, hdr, BOOT_RSIP_CFG_TLV, &cfg, sizeof(cfg));
		flash_area_close(fap);
	}

	if (!found) {
		RTK_LOGE(NOTAG, "RSIP is on, but the %s image has no RSIP TLVs\n", name);
		FIH_PANIC;
	}

	/* As the SDK's BOOT_LoadIMG3(): wait for idle before writing an IV */
	RSIP_WAIT_IDLE();
	RSIP_IV_Set(iv_idx, iv);

	return cfg;
}

static bool BOOT_RSIP_Is_GCM(u8 cfg, u8 img_index)
{
	return MANIFEST_RSIP_GET_IMG_MODE(img_index, cfg) == MANIFEST_RSIP_GCM_MODE;
}

static bool BOOT_RSIP_Mode_Valid(u8 cfg, u8 img_index)
{
	return MANIFEST_RSIP_GET_IMG_MODE(img_index, cfg) != MANIFEST_RSIP_INVALID_MODE;
}

/* GCM tag block at slot offset off: a 0x20 header (image_size = padded tag
 * size) then the tag, as the SDK loader expects. Returns the block size, or 0
 * if invalid; *tag_off is the slot offset of the tag.
 */
static u32 BOOT_RSIP_GCM_Tag_Block(uint8_t id, u32 off, u32 *tag_off)
{
	const struct flash_area *fap = NULL;
	uint8_t hdr[BOOT_GCM_TAG_HDR_SIZE];
	u32 size = 0;

	if (flash_area_open(id, &fap) == 0) {
		if ((flash_area_read(fap, off, hdr, sizeof(hdr)) == 0) &&
			(_memcmp(hdr, BOOT_GCM_TAG_MAGIC, sizeof(BOOT_GCM_TAG_MAGIC)) == 0)) {
			size = hdr[8] | (hdr[9] << 8) | (hdr[10] << 16) | ((u32)hdr[11] << 24);
		}
		flash_area_close(fap);
	}
	if ((size == 0) || ((size % 32) != 0)) {
		return 0;
	}
	*tag_off = off + BOOT_GCM_TAG_HDR_SIZE;
	return BOOT_GCM_TAG_HDR_SIZE + size;
}

/* With RSIP on, drop an upgrade image without valid RSIP TLVs (and a tag block
 * for GCM) before MCUboot overwrites the primary slot: it could not boot.
 */
int boot_rsip_check_upgrade(uint32_t image_id)
{
	const struct flash_area *fap = NULL;
	struct image_header hdr;
	uint8_t iv[8];
	uint8_t cfg;
	int rc;

	if (SYSCFG_OTP_RSIPEn() != TRUE) {
		return 0;
	}

	rc = flash_area_open(FLASH_AREA_IMAGE_SECONDARY(image_id), &fap);
	if (rc != 0) {
		return rc;
	}

	rc = flash_area_read(fap, 0, &hdr, sizeof(hdr));
	if ((rc == 0) && (hdr.ih_magic == IMAGE_MAGIC)) {
		u8 img_index = (image_id == 0) ? MANIFEST_SECURE_IMG3_ID : MANIFEST_AP_NP_IMG2_ID;
		bool ok = BOOT_RSIP_Read_TLV(fap, &hdr, BOOT_RSIP_IV_TLV, iv, sizeof(iv)) &&
				  BOOT_RSIP_Read_TLV(fap, &hdr, BOOT_RSIP_CFG_TLV, &cfg, sizeof(cfg)) &&
				  BOOT_RSIP_Mode_Valid(cfg, img_index);
		if (ok && BOOT_RSIP_Is_GCM(cfg, img_index)) {
			u32 tag_off;
			ok = (BOOT_RSIP_GCM_Tag_Block(FLASH_AREA_IMAGE_SECONDARY(image_id),
										  hdr.ih_hdr_size, &tag_off) != 0);
		}
		if (!ok) {
			RTK_LOGE(NOTAG, "RSIP is on, upgrade image is not a valid RSIP image: erased\n");
			rc = flash_area_erase(fap, 0, flash_area_get_size(fap));
		}
	}
	flash_area_close(fap);

	return rc;
}

#define BOOT_OTF_CHECK(rc, name)					\
	do {								\
		if (FIH_NOT_EQ(rc, FIH_SUCCESS)) {			\
			RTK_LOGE(NOTAG, name " OTF config failed\n");	\
			FIH_PANIC;					\
		}							\
	} while (0)
#else
#define BOOT_OTF_CHECK(rc, name) ((void)0)
#endif

/* Walk the NP sub-images (XIP, SRAM, PSRAM) at the head of the app slot, copy
 * the RAM ones to their run address and point the NP boot register at the one
 * carrying NP_BOOT_INDEX. Returns the bytes the NP part occupies in the slot.
 */
static u32 Boot_Copy_NP_Image(uint32_t np_logic_addr)
{
	static const char *const NpLabel[] = {"NP XIP IMG", "NP SRAM", "NP PSRAM"};
	u32 StartAddr = np_logic_addr;
	IMAGE_HEADER ImgHdr;
	u32 DstAddr, Len;
	u32 i;

	for (i = 0; i < 3; i++) {
		BOOT_ROM_Copy((void *)&ImgHdr, (void *)StartAddr, IMAGE_HEADER_LEN);
		if (_memcmp(ImgHdr.signature, ImagePattern, sizeof(ImagePattern)) != 0) {
			return 0;
		}

		DstAddr = ImgHdr.image_addr - IMAGE_HEADER_LEN;
		Len = ImgHdr.image_size + IMAGE_HEADER_LEN;

		if (ImgHdr.boot_index == NP_BOOT_INDEX) {
			RTK_LOGD(NOTAG, "NP_BOOT_INDEX: %x\n", ImgHdr.image_addr);
			HAL_WRITE32(SYSTEM_CTRL_BASE, REG_LSYS_BOOT_ADDR_KM4NS, ImgHdr.image_addr);
		}

		RTK_LOGI(NOTAG, "%s[%08x:%x]\n", NpLabel[i], DstAddr, Len);
		if ((!IS_FLASH_ADDR(DstAddr)) && (Len > IMAGE_HEADER_LEN)) {
			BOOT_ROM_Copy((void *)DstAddr, (void *)StartAddr, Len);
			DCache_CleanInvalidate(DstAddr, Len);
		}

		StartAddr += Len;
	}
	return StartAddr - np_logic_addr;
}

static void BOOT_RSIP_MMU_Config(uint32_t flash_phy_addr,
								 uint8_t app_flash_id,
								 uint32_t app_flash_offset,
								 uint32_t app_flash_size,
								 uint32_t ap_logic_addr,
								 uint32_t np_logic_addr)
{
	FIH_DECLARE(fih_rc, FIH_FAILURE);
	struct image_header hdr_img;
	uint32_t np_size;
	uint32_t ap_size;
	uint32_t start, end;
	u8 rsip_cfg = BOOT_RSIP_CFG_NONE;
	u32 tag_np = 0, tag_ap = 0;
	u32 gcm_tag_np = 0, gcm_tag_ap = 0;

	if (BOOT_RSIP_Load_Image(app_flash_id, &hdr_img) != 0) {
		/* MCUboot validated this slot moments ago; failing to read it back
		 * leaves nothing sane to map. */
		RTK_LOGE(NOTAG, "app image header read failed\n");
		FIH_PANIC;
	}
#ifdef BOOT_RSIP_IV_TLV
	rsip_cfg = BOOT_RSIP_Load_Config(app_flash_id, &hdr_img, RSIP_IV1, "app");
#endif

#ifdef BOOT_RSIP_IV_TLV
	/* GCM: each region is preceded by its tag block in the slot */
	if (BOOT_RSIP_Is_GCM(rsip_cfg, MANIFEST_AP_NP_IMG2_ID)) {
		u32 np_tag_off = 0;

		tag_np = BOOT_RSIP_GCM_Tag_Block(app_flash_id, hdr_img.ih_hdr_size, &np_tag_off);
		if ((tag_np == 0) || (tag_np > hdr_img.ih_img_size)) {
			RTK_LOGE(NOTAG, "RSIP GCM: app image has no tag block\n");
			FIH_PANIC;
		}
		gcm_tag_np = flash_phy_addr + app_flash_offset + np_tag_off;
	}
#endif

	/* NP: map the slot so the NP image (after the MCUboot header and its GCM
	 * tag block) starts at np_logic_addr.
	 */
	RSIP_MMU_Config(MMU_ID1, np_logic_addr - hdr_img.ih_hdr_size,
					(u32)__km4ns_flash_text_end__,
					flash_phy_addr + app_flash_offset + tag_np);
	RSIP_MMU_Cmd(MMU_ID1, ENABLE);
	RSIP_MMU_Cache_Clean();

	FIH_CALL(BOOT_ROM_OTFCheck, fih_rc, np_logic_addr, np_logic_addr + app_flash_size,
			 RSIP_IV1, RSIP_REGION1, RSIP_KEY_NUM1, gcm_tag_np, rsip_cfg,
			 MANIFEST_AP_NP_IMG2_ID);
	BOOT_OTF_CHECK(fih_rc, "NP");
	np_size = Boot_Copy_NP_Image(np_logic_addr);

#ifdef BOOT_RSIP_IV_TLV
	if (gcm_tag_np != 0) {
		u32 ap_tag_off = 0;

		tag_ap = BOOT_RSIP_GCM_Tag_Block(app_flash_id,
										 hdr_img.ih_hdr_size + tag_np + np_size,
										 &ap_tag_off);
		if ((tag_ap == 0) || (tag_ap > hdr_img.ih_img_size - tag_np - np_size)) {
			RTK_LOGE(NOTAG, "RSIP GCM: app AP image has no tag block\n");
			FIH_PANIC;
		}
		gcm_tag_ap = flash_phy_addr + app_flash_offset + ap_tag_off;
	}
#endif
	ap_size = hdr_img.ih_img_size - tag_np - np_size - tag_ap;

	RTK_LOGI(NOTAG, "np: %u, ap: %u, img: %u\n", np_size, ap_size, hdr_img.ih_img_size);

	/* AP: the Zephyr NS image follows the NP sub-images in the slot */
	RSIP_MMU_Config(MMU_ID2, ap_logic_addr + hdr_img.ih_hdr_size,
					(u32)__km4tz_flash_text_end__,
					flash_phy_addr + app_flash_offset + tag_np + np_size + tag_ap +
					hdr_img.ih_hdr_size);
	RSIP_MMU_Cmd(MMU_ID2, ENABLE);
	RSIP_MMU_Cache_Clean();

	start = ap_logic_addr + hdr_img.ih_hdr_size;
	end = start + ap_size;
	FIH_CALL(BOOT_ROM_OTFCheck, fih_rc, start, end, RSIP_IV1, RSIP_REGION2, RSIP_KEY_NUM1,
			 gcm_tag_ap, rsip_cfg, MANIFEST_AP_NP_IMG2_ID);
	BOOT_OTF_CHECK(fih_rc, "AP");

#ifdef BL2
	/* Secure image: map its slot so the code after the MCUboot header starts
	 * at S_CODE_START, the address tfm_s is linked for.
	 */
#ifdef BOOT_RSIP_IV_TLV
	struct image_header hdr_s;
	u32 tag_s = 0, s_tag_off = 0;
	u32 gcm_tag_s = 0;

	if (BOOT_RSIP_Load_Image(FLASH_AREA_IMAGE_PRIMARY(0), &hdr_s) != 0) {
		RTK_LOGE(NOTAG, "secure image header read failed\n");
		FIH_PANIC;
	}
	rsip_cfg = BOOT_RSIP_Load_Config(FLASH_AREA_IMAGE_PRIMARY(0), &hdr_s, RSIP_IV3, "secure");

	if (BOOT_RSIP_Is_GCM(rsip_cfg, MANIFEST_SECURE_IMG3_ID)) {
		tag_s = BOOT_RSIP_GCM_Tag_Block(FLASH_AREA_IMAGE_PRIMARY(0), hdr_s.ih_hdr_size,
										&s_tag_off);
		if ((tag_s == 0) || (tag_s > hdr_s.ih_img_size)) {
			RTK_LOGE(NOTAG, "RSIP GCM: secure image has no tag block\n");
			FIH_PANIC;
		}
		gcm_tag_s = flash_phy_addr + S_IMAGE_PRIMARY_PARTITION_OFFSET + s_tag_off;
	}

	RSIP_MMU_Config(MMU_ID3, S_CODE_START - hdr_s.ih_hdr_size, BOOT_IMG3_XIP_END,
					flash_phy_addr + S_IMAGE_PRIMARY_PARTITION_OFFSET + tag_s);
	RSIP_MMU_Cmd(MMU_ID3, ENABLE);
	RSIP_MMU_Cache_Clean();

	/* Decrypt the image only, not its plaintext header, GCM tag and TLVs */
	start = S_CODE_START;
	end = start + hdr_s.ih_img_size - tag_s;
	FIH_CALL(BOOT_ROM_OTFCheck, fih_rc, start, end, RSIP_IV3, RSIP_REGION3, RSIP_KEY_NUM0,
			 gcm_tag_s, rsip_cfg, MANIFEST_SECURE_IMG3_ID);
	BOOT_OTF_CHECK(fih_rc, "S");

	/* BL2 reads the secure vector table through this window next */
	RSIP_MMU_Cache_Clean();
	DCache_CleanInvalidate(0xFFFFFFFF, 0xFFFFFFFF);
	ICache_Invalidate();
#else
	RSIP_MMU_Config(MMU_ID3, S_CODE_START - hdr_img.ih_hdr_size,
					(u32)__km4tz_img3_text_end__,
					flash_phy_addr + S_IMAGE_PRIMARY_PARTITION_OFFSET);
	RSIP_MMU_Cmd(MMU_ID3, ENABLE);
	RSIP_MMU_Cache_Clean();
#endif
#endif
}

/* EFUSE_Get_Info() function ID and decoding, from the SDK's
 * rom/include/ameba_chipinfo_rom.h (enum OTP_Info), which the HAL does not carry. */
#define BOOT_OTP_INFO_SECURITY	1
#define BOOT_OTP_INFO_IS_EN(x)	((x) == 3 || (x) == 0)

/* Read-only report of the OTP fields TF-M depends on. */
static void BOOT_OTP_Report(void)
{
	u8 sec = EFUSE_Get_Info(BOOT_OTP_INFO_SECURITY);
	u32 ota = SYSCFG_OTP_OTAAddr();
	u8 cfg367 = 0xFF, cfg369 = 0xFF;

	RTK_LOGI(NOTAG, "OTP: TrustZone(OTP_Security)=%s raw=0x%x, OTA2=0x%x(%s), RSIP=%d, SBOOT=%d\n",
			 BOOT_OTP_INFO_IS_EN(sec) ? "EN" : "DIS", sec, ota,
			 (ota == 0xFFFF) ? "unset" : "set", SYSCFG_OTP_RSIPEn(), SYSCFG_OTP_SBootEn());

	/* 0x367[6]: secure-only bit of User_defined1 (IAK at 0x380) */
	(void)OTP_Read8(0x367, &cfg367);
	(void)OTP_Read8(0x369, &cfg369);
	RTK_LOGI(NOTAG, "OTP: 0x367=0x%02x (UDF1 0x380~0x3BF %s), 0x369=0x%02x\n",
			 cfg367, (cfg367 & BIT(6)) ? "NS-readable" : "secure-only", cfg369);

	/* Whether User_defined1 holds anything: an unprogrammed byte reads 0xFF. */
	u32 blank = 0;
	for (u32 i = 0; i < 32; i++) {
		u8 b = 0;
		(void)OTP_Read8(0x380 + i, &b);
		blank += (b == 0xFF);
	}
	RTK_LOGI(NOTAG, "OTP: 0x380~0x39F %s (%u/32 bytes 0xFF)\n",
			 (blank == 32) ? "blank" : "programmed", blank);
}

/* Read-only dump of the SRAM MPC set by BOOT_RAM_TZCfg(). */
static void BOOT_MPC_Report(void)
{
	MPC_TypeDef *mpc = AP_MPC2;

	RTK_LOGI(NOTAG, "MPC2: ctrl=0x%x lock=0x%x e0=[%08x:%08x] e1=[%08x:%08x]\n",
			 mpc->IDAU_CTRL, mpc->IDAU_LOCK,
			 mpc->MPC_Entry[0].IDAU_BAx, mpc->MPC_Entry[0].IDAU_LAx,
			 mpc->MPC_Entry[1].IDAU_BAx, mpc->MPC_Entry[1].IDAU_LAx);
}

void boot_prepare(uint32_t flash_phy_addr,
				  uint8_t app_flash_id,
				  uint32_t app_flash_offset,
				  uint32_t app_flash_size,
				  uint32_t ap_logic_addr,
				  uint32_t np_logic_addr)
{
	FIH_DECLARE(fih_rc, FIH_FAILURE);

	BOOT_ReasonSet();

	/* boot reason could be BOR on POR/chip-en reset; IWDG/DSLP power SRAM down */
	if ((BOOT_Reason() == 0) ||
		(BOOT_Reason() & (AON_BIT_RSTF_BOR | AON_BIT_RSTF_IWDG | AON_BIT_RSTF_DSLP))) {
		memset(GBSS_DEV, 0, sizeof(GBSS_TypeDef));
	}

	/* A debugger reset of one CPU must reset the other CPU and the peripherals */
	if (BOOT_Reason() & (AON_BIT_RSTF_WARM_KM4NS | AON_BIT_RSTF_WARM_KM4TZ)) {
		Peripheral_Reset();
	}

	BOOT_SOC_ClkSet();
	BOOT_Log_Init();
	BOOT_RccConfig();
	BOOT_ResetMask_Config();

	if (BOOT_PSRAM_Init() == RTK_FAIL) {
		BOOT_Pad_Ctrl();
	}

	BOOT_OTP_Report();

#ifndef BOOT_RSIP_IV_TLV
	if (SYSCFG_OTP_RSIPEn() == TRUE) {
		RTK_LOGE(NOTAG, "RSIP is enabled in OTP, not supported by this loader yet\n");
		FIH_PANIC;
	}
#endif

	BOOT_RSIP_MMU_Config(flash_phy_addr, app_flash_id, app_flash_offset,
						 app_flash_size, ap_logic_addr, np_logic_addr);

	BOOT_Data_Flash_Init();
	flash_highspeed_setup();

	/* Shell goes to NP: mask the AP LOGUART interrupt first, as the SDK does */
	LOGUART_INTCoreConfig(LOGUART_DEV, LOGUART_BIT_INTR_MASK_AP, DISABLE);
	InterruptDis(UART_LOG_IRQ);

	FIH_CALL(BOOT_RAM_TZCfg, fih_rc);
	if (FIH_NOT_EQ(fih_rc, FIH_SUCCESS)) {
		RTK_LOGE(NOTAG, "Boot tz config failed\n");
		FIH_PANIC;
	}
	BOOT_MPC_Report();

	BOOT_Enable_NP(TRUE);
}

/* RamStartTable.FlashStartFun: the ROM enters BL2 here. Overrides the __weak
 * SDK flow in bootloader_km55tz.c.
 */
void BOOT_Image1(void)
{
#ifdef CONFIG_MCUBOOT
	extern void z_arm_reset(void);
	z_arm_reset();
#else
	extern void Reset_Handler(void);
	Reset_Handler();
#endif
}
