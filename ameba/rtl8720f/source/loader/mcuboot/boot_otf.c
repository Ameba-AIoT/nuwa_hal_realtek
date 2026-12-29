/*
 * Copyright (c) 2026, Realtek Semiconductor Corp.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * RAM BOOT_ROM_OTFCheck() for TF-M BL2 RSIP builds, overriding the ROM one. As
 * in the SDK loader, the RSIP mode comes from the manifest's RSIPConfig; the
 * ROM copy instead requires it to equal the OTP mode.
 */

#include <ameba_soc.h>
#include <boot_security_km55tz.h>	/* ameba_secure_boot.h: prototype, MANIFEST_RSIP_* */

static const char *const TAG = "BOOT";

fih_ret BOOT_ROM_OTFCheck(u32 start_addr, u32 end_addr, u32 IV_index, u32 OTF_index,
						  u8 RSIP_KEY_ID, u32 GCM_TagBase, u8 RSIPConfig, u8 img_index)
{
	u32 manifest_value;
	u32 rsip_mode;

	/* 1. check if RSIP enable */
	if (FIH_NOT_EQ(TRUE, SYSCFG_OTP_RSIPEn())) {
		FIH_RET(FIH_SUCCESS);
	}

	/* 2. RSIP mode of this image from the manifest */
	manifest_value = MANIFEST_RSIP_GET_IMG_MODE(img_index, RSIPConfig);
	if (manifest_value == MANIFEST_RSIP_CTR_MODE) {
		rsip_mode = OTF_CTR_MODE;
	} else if (manifest_value == MANIFEST_RSIP_XTS_MODE) {
		rsip_mode = OTF_XTS_MODE;
	} else if (manifest_value == MANIFEST_RSIP_GCM_MODE) {
		rsip_mode = OTF_GCM_MODE;
	} else {
		FIH_RET(SBOOT_ERR_OTF_CHK_FAIL);
	}

	/* 3. GCM keeps its tags in a flash area of their own */
	if (rsip_mode == OTF_GCM_MODE) {
		if (GCM_TagBase == 0) {
			RTK_LOGE(TAG, "IMG%d RSIP GCM needs a tag area\n", img_index);
			FIH_RET(FIH_FAILURE);
		}
		RSIP_OTF_Set_GCM_Tag_Length(1 << (MANIFEST_RSIP_CFG_GET_GCM_TAG_LEN(RSIPConfig) + 2));
	}

	/* 4. enable otf entry */
	RSIP_OTF_Enable(OTF_index, start_addr, end_addr, ENABLE, IV_index, RSIP_KEY_ID, rsip_mode,
					GCM_TagBase);
	RSIP_OTF_Cmd(ENABLE);

	RTK_LOGI(TAG, "IMG%d OTF EN, mode %u\n", img_index, rsip_mode);
	FIH_RET(FIH_SUCCESS);
}
