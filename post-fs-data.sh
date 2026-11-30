#!/system/bin/sh
# CoreType — Self-Healing Bootloop Guard, OTA Auto-Resync, Profile & iOS Emoji Sync
# Runs in post-fs-data BEFORE Magisk/KernelSU mounts module overlays and BEFORE Zygote starts.

MODDIR="${0%/*}"

# shellcheck disable=SC1091
. "$MODDIR/lib/common.sh"
# shellcheck disable=SC1091
. "$MODDIR/lib/profiles.sh"
# shellcheck disable=SC1091
. "$MODDIR/lib/font_xml.sh"
# shellcheck disable=SC1091
. "$MODDIR/lib/engine.sh"
# shellcheck disable=SC1091
. "$MODDIR/lib/emoji.sh"
# shellcheck disable=SC1091
. "$MODDIR/lib/gms_fonts.sh"

ct_init_dirs
BOOT_FILE="$CT_DATA_DIR/boot_attempts"

# 1. Self-Healing Bootloop Guard:
#    If 2 consecutive boots fail to reach sys.boot_completed=1, CoreType auto-disables itself
#    so the next boot is guaranteed 100% stock HyperOS/Android.
_attempts=0
if [ -r "$BOOT_FILE" ]; then
    _raw=$(tr -cd '0-9' < "$BOOT_FILE" 2>/dev/null)
    [ -n "$_raw" ] && _attempts="$_raw"
fi

if [ "$_attempts" -ge 2 ]; then
    touch "$MODDIR/disable" 2>/dev/null || true
    printf '0\n' > "$BOOT_FILE" 2>/dev/null || true
    ct_state_set "status" "safe_disabled"
    ct_state_set "bootloop_guard" "triggered"
    ct_log "SAFE_MODE: auto-disabled CoreType after $_attempts incomplete boots"
    exit 0
fi

printf '%s\n' "$((_attempts + 1))" > "$BOOT_FILE" 2>/dev/null || true

# 2. Pre-Zygote master integrity check
if ! ct_verify_all_masters "$MODDIR/fonts"; then
    touch "$MODDIR/disable" 2>/dev/null || true
    ct_state_set "status" "safe_disabled"
    ct_log "SAFE_MODE: corrupt/missing master ${CT_FAILED_MASTER:-unknown}, auto-disabled module"
    exit 0
fi

WANT_PROFILE=$(ct_conf_get "profile" "dynamic_optical")
APPLIED_PROFILE=$(ct_conf_get "applied_profile" "")
if ! ct_profile_valid "$WANT_PROFILE"; then
    WANT_PROFILE="dynamic_optical"
fi

WANT_BIAS=$(ct_conf_get "weight_bias" "0")
APPLIED_BIAS=$(ct_conf_get "applied_weight_bias" "")
WANT_CONTRAST=$(ct_conf_get "contrast_mode" "balanced")
APPLIED_CONTRAST=$(ct_conf_get "applied_contrast_mode" "")
ct_load_weight_curve "$WANT_BIAS" "$WANT_CONTRAST"

WANT_GMS_FONTS=$(ct_conf_get "gms_fonts_enabled" "1")
[ "$WANT_GMS_FONTS" = "0" ] || WANT_GMS_FONTS="1"

WANT_EMOJI=$(ct_conf_get "emoji_enabled" "1")
[ "$WANT_EMOJI" = "0" ] || WANT_EMOJI="1"
APPLIED_EMOJI=$(ct_conf_get "applied_emoji" "")

WANT_PRESERVE_MISANS=$(ct_conf_get "preserve_misans" "0")
[ "$WANT_PRESERVE_MISANS" = "1" ] || WANT_PRESERVE_MISANS="0"
APPLIED_PRESERVE_MISANS=$(ct_conf_get "applied_preserve_misans" "0")

WANT_TRUE_ITALIC=$(ct_conf_get "true_italic" "0")
[ "$WANT_TRUE_ITALIC" = "1" ] || WANT_TRUE_ITALIC="0"
APPLIED_TRUE_ITALIC=$(ct_conf_get "applied_true_italic" "0")

CT_PRESERVE_MISANS="$WANT_PRESERVE_MISANS"
CT_TRUE_ITALIC="$WANT_TRUE_ITALIC"

# 3. Automatic ROM / HyperOS OTA Detection & Resync
LIVE_FP=$(ct_get_fingerprint)
SAVED_FP=$(ct_conf_get "build_fingerprint" "")
OTA_CHANGED=0
if [ -n "$LIVE_FP" ] && [ -n "$SAVED_FP" ] && [ "$LIVE_FP" != "$SAVED_FP" ]; then
    OTA_CHANGED=1
fi

if [ "$OTA_CHANGED" = "1" ]; then
    ct_log "OTA detected ($SAVED_FP -> $LIVE_FP); resyncing stock slots, emoji & font XMLs"
    ct_sync_stock_slots "$MODDIR" "/system/fonts" "/product/fonts"
    ct_sync_emoji_slots "$MODDIR" "$WANT_EMOJI" "/system/fonts"
    if ct_patch_all_xmls "$MODDIR" "$WANT_PROFILE" 1 ""; then
        ct_conf_set "build_fingerprint" "$LIVE_FP"
        ct_conf_set "applied_profile" "$WANT_PROFILE"
        ct_conf_set "applied_weight_bias" "$CT_WEIGHT_BIAS"
        ct_conf_set "applied_contrast_mode" "$CT_CONTRAST_MODE"
        ct_conf_set "rom_curve" "${CT_ROM_CURVE:-hyperos_mipro}"
        ct_conf_set "applied_emoji" "$WANT_EMOJI"
        ct_conf_set "applied_preserve_misans" "$WANT_PRESERVE_MISANS"
        ct_conf_set "applied_true_italic" "$WANT_TRUE_ITALIC"
        ct_conf_set "ota_status" "resynced"
        ct_log "OTA resync complete (patched=$CT_PATCHED_COUNT curve=${CT_ROM_CURVE:-hyperos_mipro} emoji=$CT_EMOJI_ACTIVE)"
    else
        touch "$MODDIR/disable" 2>/dev/null || true
        ct_state_set "status" "safe_disabled"
        ct_log "SAFE_MODE: OTA XML resync failed validation, auto-disabled module"
        exit 0
    fi
else
    # Verify mapped stock slots exist before mount; repair from masters if missing
    ct_load_slots
    CT_PRESERVE_MISANS="$WANT_PRESERVE_MISANS"
    CT_TRUE_ITALIC="$WANT_TRUE_ITALIC"
    _slot_missing=0
    [ -s "$CT_DATA_DIR/slots.conf" ] || _slot_missing=1
    for _req in "$CT_SLOT_TEXT" "$CT_SLOT_DISP" "$CT_SLOT_FLEX" "$CT_SLOT_ITAL" "$CT_SLOT_DITAL"; do
        if [ -z "$_req" ] || [ ! -s "$MODDIR/system/fonts/$_req" ]; then
            _slot_missing=1
        fi
    done
    _layout_changed=0
    if [ "$WANT_PRESERVE_MISANS" != "$APPLIED_PRESERVE_MISANS" ] \
        || [ "$WANT_TRUE_ITALIC" != "$APPLIED_TRUE_ITALIC" ]; then
        _layout_changed=1
    fi
    if [ "$_slot_missing" = "1" ] || [ "$_layout_changed" = "1" ]; then
        ct_sync_stock_slots "$MODDIR" "/system/fonts" "/product/fonts"
        ct_sync_emoji_slots "$MODDIR" "$WANT_EMOJI" "/system/fonts"
        ct_conf_set "applied_emoji" "$WANT_EMOJI"
        ct_conf_set "applied_preserve_misans" "$WANT_PRESERVE_MISANS"
        ct_conf_set "applied_true_italic" "$WANT_TRUE_ITALIC"
        if [ "$_layout_changed" = "1" ]; then
            ct_log "Applied slot layout toggle: preserve_misans=$WANT_PRESERVE_MISANS true_italic=$WANT_TRUE_ITALIC"
        else
            ct_log "Self-repaired missing stock font slot links from local masters"
        fi
    elif [ "$WANT_EMOJI" != "$APPLIED_EMOJI" ]; then
        ct_sync_emoji_slots "$MODDIR" "$WANT_EMOJI" "/system/fonts"
        ct_conf_set "applied_emoji" "$WANT_EMOJI"
        ct_log "Applied iOS Emoji toggle: enabled=$WANT_EMOJI active=$CT_EMOJI_ACTIVE"
    fi

    # 4. Apply pending optical profile, dynamic weight curve, or layout changes from WebUI
    if [ "$_layout_changed" = "1" ] \
        || [ "$WANT_PROFILE" != "$APPLIED_PROFILE" ] \
        || [ "$CT_WEIGHT_BIAS" != "$APPLIED_BIAS" ] \
        || [ "$CT_CONTRAST_MODE" != "$APPLIED_CONTRAST" ]; then
        if ct_patch_all_xmls "$MODDIR" "$WANT_PROFILE" 0 ""; then
            ct_conf_set "applied_profile" "$WANT_PROFILE"
            ct_conf_set "applied_weight_bias" "$CT_WEIGHT_BIAS"
            ct_conf_set "applied_contrast_mode" "$CT_CONTRAST_MODE"
            ct_conf_set "rom_curve" "${CT_ROM_CURVE:-hyperos_mipro}"
            ct_log "Applied profile='$WANT_PROFILE' curve=${CT_ROM_CURVE:-hyperos_mipro}/bias=$CT_WEIGHT_BIAS/$CT_CONTRAST_MODE (patched=$CT_PATCHED_COUNT)"
        fi
    fi
fi

# 5. Non-destructive read-only bind-mount over GMS dynamic emoji & Latin font caches
if [ "$WANT_EMOJI" = "1" ]; then
    ct_bind_gms_emoji_cache "$MODDIR" "/data/fonts/files"
fi
if [ "$WANT_GMS_FONTS" = "1" ]; then
    ct_bind_gms_latin_fonts "$MODDIR"
fi
ct_conf_set "applied_gms_fonts" "$WANT_GMS_FONTS"
