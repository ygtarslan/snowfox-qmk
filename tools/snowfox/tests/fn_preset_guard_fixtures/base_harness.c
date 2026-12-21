#include "quantum.h"
#include "via.h"
#include "debug.h"
#include "nvm_eeconfig.h"
#include "eeprom.h"
#include "bootmagic.h"
bool process_record_kb(uint16_t code,keyrecord_t *record);
bool process_quantum(uint16_t code,keyrecord_t *record);
#include "raw_hid.h"
#include "matrix.h"
#include "dynamic_keymap.h"
#include "snowfox.h"
#include "fn_presets.h"
#include "radio.h"
#include "sled1734x.h"
#include "nvm_eeprom_eeconfig_internal.h"
#include "nvm_eeprom_via_internal.h"
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

enum { BASE=0x800, V=VIA_EEPROM_MAGIC_ADDR, L=VIA_EEPROM_LAYOUT_OPTIONS_ADDR,
       MAP=VIA_EEPROM_CONFIG_END, STRIDE=MATRIX_ROWS*MATRIX_COLS*2,
       FN=MAP+SNOWFOX_FN*STRIDE, MACROS=MAP+STRIDE*4 };
static uint8_t bytes[EEPROM_SIZE], before[EEPROM_SIZE], original[EEPROM_SIZE];
static const char *stage;
static int read_address=-1, read_len=0, read_at=0, read_seen=0, fault_reads=0;
static int want=2, write_fail=-1, cut_after=-1, cut_slot=-1, cut_seen=0, writes, erases, attempts, all_fail;
static uint32_t now;
static bool boot_key;
static unsigned reset_count, dfu_count;
static struct { jmp_buf context; uint8_t host_padding[1024]; } test_jump;
#define cut (test_jump.context)
keymap_config_t keymap_config;
debug_config_t debug_config;
bool disable_action_cache;

static void hex(const uint8_t *p, size_t n) { for(size_t i=0;i<n;++i) printf("%02x",p[i]); }
void fake_iap(uintptr_t *args, uint32_t *result) {
    size_t off=args[1]-BASE, n=args[3];
    assert(off+n<=sizeof(bytes) && n && n<=64 && off/64==(off+n-1)/64);
    uint8_t *data=(uint8_t*)args[2];
    if (args[0]==62) {
        if (all_fail || ((int)off==read_address && (int)n==read_len && (++read_seen==read_at || read_at<0))) {
            ++fault_reads;
            if (fault_reads<16) printf("RFAIL %04zx %zu\n",off+BASE,n);
            memset(data,0x33,n); /* caller must discard data on failure */
            result[0]=1;
        } else {
            memcpy(data,bytes+off,n);
        }
        return;
    }
    assert(args[0]==61);
    ++attempts;
    bool erase=n==64;
    for(size_t i=0;i<n && erase;++i) erase=data[i]==255;
    printf("%s %04zx %zu ",erase ? "ERASE" : "WRITE",off+BASE,n);
    hex(bytes+off,n); printf(" -> "); hex(data,n);
    if ((int)off==write_fail) {
        printf(" FAILED unchanged\n"); result[0]=1; return;
    }
    puts("");
    memcpy(bytes+off,data,n); ++writes; erases+=erase;
    if (writes==cut_after || ((int)off==cut_slot && ++cut_seen==want)) longjmp(cut,1);
}

static void begin(const char *name) {
    stage=name;
    memcpy(before,bytes,sizeof(bytes));
    writes=erases=attempts=fault_reads=read_seen=cut_seen=0;
    all_fail=0; read_address=write_fail=cut_after=cut_slot=-1; boot_key=false;
    printf("\nCASE %s BEFORE ",stage); hex(bytes,sizeof(bytes)); puts("");
}
static unsigned diffs(int a,int b) {
    unsigned n=0; for(int i=a;i<b;++i) n+=bytes[i]!=before[i]; return n;
}
static void finish(void) {
    printf("AFTER "); hex(bytes,sizeof(bytes)); puts("");
    printf("SUMMARY %s writes=%d erase=%d attempts=%d faults=%d diffs(core,layout,base+frow,fn,macro)=%u,%u,%u,%u,%u kb=%08x user=%08x\n",
           stage,writes,erases,attempts,fault_reads,diffs(0,V),diffs(L,MAP),diffs(MAP,FN),
           diffs(FN,MACROS),diffs(MACROS,EEPROM_SIZE),eeconfig_read_kb(),eeconfig_read_user());
}
static void raw(uint8_t cmd,uint8_t id,uint8_t value,uint8_t result) {
    uint8_t message[32]={cmd,0,id,value};
    raw_hid_receive(message,sizeof(message));
    assert(message[0]==result);
}
static void healthy(void) { memcpy(bytes,original,sizeof(bytes)); }
static void layout(uint8_t preset) {
    assert(snowfox_fn_preset_current()==preset);
}
static void macros_cleared(void) {
    for(int i=MACROS;i<EEPROM_SIZE;++i) assert(!bytes[i]);
}
static void write_cell_direct(int layer,int row,int col,uint16_t code) {
    const int off=MAP+layer*STRIDE+(row*MATRIX_COLS+col)*2;
    bytes[off]=code>>8; bytes[off+1]=code;
}
static void word_direct(size_t off,uint32_t word) {
    for(int i=0;i<4;++i) bytes[off+i]=word>>(8*i);
}
static void setup_healthy(void) {
    memset(bytes,255,sizeof(bytes));
    bytes[0]=EECONFIG_MAGIC_NUMBER&255; bytes[1]=EECONFIG_MAGIC_NUMBER>>8;
    bytes[2]=0; bytes[3]=2; bytes[4]=0x80; bytes[5]=0x04;
    bytes[(uintptr_t)EECONFIG_CONNECTION]=2;
    word_direct((uintptr_t)EECONFIG_KEYBOARD,SNOWFOX_RADIO_SETTINGS|SNOWFOX_GAUGE_READY|SNOWFOX_PROFILE_READY|5|(4<<SNOWFOX_RGB_IDLE_SHIFT));
    word_direct((uintptr_t)EECONFIG_USER,SNOWFOX_VIA_SETTINGS|0x0579);
    rgb_config_t rgb={.enable=true,.mode=RGB_MATRIX_SOLID_COLOR,.hsv={12,34,56},.speed=32,.flags=LED_FLAG_ALL};
    memcpy(bytes+(uintptr_t)EECONFIG_RGB_MATRIX,&rgb,sizeof(rgb));
    bytes[V]=1; bytes[V+1]=0x46; bytes[V+2]=0x53; bytes[L]=0x89;
    for(int i=MAP;i<MACROS;++i) bytes[i]=(i*29+23)%251;
    write_cell_direct(SNOWFOX_FN,0,0,KC_NO);
    write_cell_direct(SNOWFOX_FN,0,1,KC_TRNS);
    write_cell_direct(SNOWFOX_FN,0,2,0xffff);
    memcpy(bytes+MACROS,"first\0second",13);
    for(int i=MACROS+13;i<EEPROM_SIZE;++i) bytes[i]=(i*7+1)%251+1;
    bytes[EEPROM_SIZE-1]=0;
    memcpy(original,bytes,sizeof(bytes));
}
static void boot(const char *name) { begin(name); keyboard_init(); finish(); }
static void assert_non_fn(void) {
    assert(!diffs(0,FN) && !diffs(MACROS,EEPROM_SIZE));
}
static void check_magic_failure(int byte,int when,const char *label) {
    healthy(); begin(label);
    read_address=V+byte; read_len=1; read_at=when;
    keyboard_init();
    assert(fault_reads==1 && erases==(when==3 ? 31 : 0));
    if (when==1) {
        assert(!diffs(V,EEPROM_SIZE));
        assert(eeconfig_read_kb()==(SNOWFOX_RADIO_SETTINGS|SNOWFOX_GAUGE_READY|SNOWFOX_PROFILE_READY|5));
    } else {
        layout(SNOWFOX_FN_ENHANCED); macros_cleared();
        assert((when==3 || !diffs(0,V)) && diffs(L,MAP)==1);
    }
    finish();
    boot("healthy boot after one failed VIA read"); assert(!writes);
}

static void legacy_fixtures(void) {
    healthy(); word_direct((uintptr_t)EECONFIG_USER,SNOWFOX_VIA_SETTINGS|0x79);
    write_cell_direct(SNOWFOX_FN,1,1,PDF(SNOWFOX_MAC));
    write_cell_direct(SNOWFOX_FN,1,2,KC_NO);
    write_cell_direct(SNOWFOX_FN,5,6,TG(SNOWFOX_F_ROW));
    write_cell_direct(SNOWFOX_FN,3,6,KC_TRNS);
    boot("healthy legacy labels, mixed default and custom");
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,1,1)==SNOWFOX_PROFILE_MAC);
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,5,6)==SNOWFOX_F_ROW_LOCK);
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,1,2)==KC_NO);
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,3,6)==KC_TRNS);
    assert(!diffs(MAP,FN) && !diffs(MACROS,EEPROM_SIZE)); boot("labels reboot"); assert(!writes);
    healthy(); word_direct((uintptr_t)EECONFIG_KEYBOARD,SNOWFOX_RADIO_SETTINGS|SNOWFOX_GAUGE_READY|5);
    write_cell_direct(1,0,0,0xcafe); write_cell_direct(1,0,1,KC_NO);
    boot("healthy layout/profile migration");
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,0,0)==0xcafe);
    assert(dynamic_keymap_get_keycode(SNOWFOX_FN,0,1)==KC_NO);
    assert(!diffs(MACROS,EEPROM_SIZE)); boot("profiles reboot"); assert(!writes);
}


static int storage_gate(const char *scenario) {
    healthy();
    if (!strcmp(scenario, "release")) {
        write_cell_direct(SNOWFOX_FN, 0, 0, KC_LSFT);
        begin("storage fault during held Shift release");
        layer_on(SNOWFOX_FN);
        keypos_t pos = {.row=0, .col=0};
        action_t press = store_or_get_action(true,pos);
        read_address=FN; read_len=1; read_at=1;
        action_t release = store_or_get_action(false,pos);
        assert(press.code == KC_LSFT && fault_reads == 1 && writes == 0);
        printf("RELEASE press=%04x release=%04x writes=%d\n", press.code, release.code, writes);
        finish();
        return press.code == release.code ? 0 : 1;
    }
    if (!strcmp(scenario, "via-write")) {
        write_cell_direct(SNOWFOX_FN, 0, 0, KC_LSFT);
        begin("Raw HID SET, first comparison read fails");
        read_address=FN; read_len=1; read_at=1;
        uint8_t message[32]={id_dynamic_keymap_set_keycode,SNOWFOX_FN,0,0,0,KC_GRV};
        raw_hid_receive(message,sizeof(message));
        assert(fault_reads == 1);
        printf("SET reply=%02x cell=%02x%02x writes=%d\n",message[0],bytes[FN],bytes[FN+1],writes);
        finish();
        return message[0] == id_unhandled && !writes && !memcmp(before,bytes,sizeof(bytes)) ? 0 : 1;
    }
    if (!strcmp(scenario, "late-config")) {
        begin("both markers valid, QMK startup keymap config fails");
        read_address=(uintptr_t)EECONFIG_KEYMAP; read_len=2; read_at=1;
        keyboard_init();
        assert(fault_reads == 1 && writes == 0);
        const uint16_t expected=before[read_address] | (before[read_address+1] << 8);
        printf("KEYMAP-CONFIG saved=%04x runtime=%04x writes=%d\n",expected,keymap_config.raw,writes);
        finish();
        return keymap_config.raw == expected ? 0 : 1;
    }
    if (!strcmp(scenario, "label-resume")) {
        const size_t addr=FN+(MATRIX_COLS+1)*2;
        word_direct((uintptr_t)EECONFIG_USER,SNOWFOX_VIA_SETTINGS|0x79);
        write_cell_direct(SNOWFOX_FN,1,1,PDF(SNOWFOX_MAC));
        boot("healthy legacy-label reference");
        assert(dynamic_keymap_get_keycode(SNOWFOX_FN,1,1)==SNOWFOX_PROFILE_MAC);
        uint8_t reference[EEPROM_SIZE];
        memcpy(reference,bytes,sizeof(reference));
        healthy();
        word_direct((uintptr_t)EECONFIG_USER,SNOWFOX_VIA_SETTINGS|0x79);
        write_cell_direct(SNOWFOX_FN,1,1,PDF(SNOWFOX_MAC));
        begin("legacy label migration loses power after committed high byte");
        cut_slot=addr; want=1;
        if(!setjmp(cut)){keyboard_init(); assert(0);}
        assert(writes==2 && !erases && bytes[addr]==(SNOWFOX_PROFILE_MAC>>8));
        finish();
        boot("legacy label migration resumes on healthy reboot");
        assert(!memcmp(reference,bytes,sizeof(reference)));
        boot("repeated boot after recovered label journal");
        assert(!writes && !memcmp(reference,bytes,sizeof(reference)));
        return 0;
    }
    begin(scenario);
    if (!strcmp(scenario,"via-magic")) {
        read_address=V; read_len=1; read_at=2;
    } else if (!strcmp(scenario,"qmk-magic")) {
        read_address=0; read_len=2; read_at=1;
    } else {
        assert(!strcmp(scenario,"healthy"));
    }
    keyboard_init();
    assert(fault_reads == (strcmp(scenario,"healthy") ? 1 : 0));
    int safe = !writes && !memcmp(before,bytes,sizeof(bytes));
    finish();
    return safe ? 0 : 1;
}

int main(int argc, char **argv) {
    printf("OFFSETS qmk=%04x via=%04x layout=%04x map=%04x fn=%04x macros=%04x last=%04x rgbsize=%zu\n",
           BASE,BASE+V,BASE+L,BASE+MAP,BASE+FN,BASE+MACROS,BASE+EEPROM_SIZE-1,sizeof(rgb_config_t));
    setup_healthy();
    if (argc == 3 && !strcmp(argv[1], "--gate")) return storage_gate(argv[2]);
    if(argc==2 && !strcmp(argv[1],"legacy")) { legacy_fixtures(); return 0; }
    const char *early[]={"VIA byte0 first check","VIA byte1 first check","VIA byte2 first check"};
    const char *late[]={"VIA byte0 second check","VIA byte1 second check","VIA byte2 second check"};
    for(int i=0;i<3;++i) { check_magic_failure(i,2,late[i]); check_magic_failure(i,1,early[i]); }
    const char *third[]={"VIA byte0 third check","VIA byte1 third check","VIA byte2 third check"};
    for(int i=0;i<3;++i) check_magic_failure(i,3,third[i]);
    healthy(); begin("one failed QMK magic word read"); read_address=0; read_len=2; read_at=1;
    keyboard_init(); assert(fault_reads==1 && erases==EEPROM_SIZE/64); macros_cleared(); layout(SNOWFOX_FN_ENHANCED); finish();
    boot("healthy boot after one failed QMK read"); assert(!writes);
    healthy(); bytes[V+1]=255; boot("true invalid VIA magic, populated"); macros_cleared(); assert(!erases); layout(SNOWFOX_FN_ENHANCED);
    healthy(); bytes[0]=255; boot("true invalid QMK magic, populated"); macros_cleared(); assert(erases==EEPROM_SIZE/64); layout(SNOWFOX_FN_ENHANCED);
    healthy(); begin("persistent VIA byte read failure"); read_address=V; read_len=1; read_at=-1;
    keyboard_init(); assert(fault_reads>1 && erases==31); macros_cleared(); finish();
    boot("healthy retry after persistent VIA byte failure"); assert(!writes);
    healthy(); begin("persistent QMK word read failure"); read_address=0; read_len=2; read_at=-1;
    keyboard_init(); assert(fault_reads>1 && erases==EEPROM_SIZE/64); macros_cleared(); finish();
    boot("healthy retry after persistent QMK word failure"); assert(!writes);
    healthy(); begin("all IAP reads fail and writes succeed"); all_fail=1;
    keyboard_init(); all_fail=0;
    assert(erases==EEPROM_SIZE/64); layout(SNOWFOX_FN_ENHANCED); macros_cleared(); finish();
    boot("healthy retry after all read failures"); assert(!writes);
    healthy(); memset(bytes,255,64); boot("interrupted erase first page only"); macros_cleared(); layout(SNOWFOX_FN_ENHANCED);
    memset(bytes,255,sizeof(bytes)); boot("erased install"); layout(SNOWFOX_FN_CLASSIC);
    boot("erased install reboot"); assert(!writes); layout(SNOWFOX_FN_CLASSIC);
    memset(bytes,255,sizeof(bytes)); begin("erased install cut after second VIA magic commit before board init");
    cut_slot=V+2;
    if(!setjmp(cut)){keyboard_init(); assert(0);}
    layout(SNOWFOX_FN_ENHANCED); finish();
    boot("reboot after erased install cut"); layout(SNOWFOX_FN_CUSTOM);
    memset(bytes,255,sizeof(bytes)); begin("erased install cut during Classic after both magics");
    cut_slot=FN+18; want=3;
    if(!setjmp(cut)){keyboard_init(); assert(0);}
    layout(SNOWFOX_FN_CUSTOM); finish();
    boot("reboot after interrupted fresh Classic"); assert(!writes); layout(SNOWFOX_FN_CUSTOM);
    healthy(); begin("failed update pre-read with non-FF target already equal");
    read_address=L; read_len=1; read_at=1;
    eeprom_update_byte((uint8_t*)L,0x89); assert(writes==1 && !diffs(0,EEPROM_SIZE)); finish();
    healthy(); begin("failed update pre-read with FF target differing from storage");
    read_address=L; read_len=1; read_at=1;
    eeprom_update_byte((uint8_t*)L,0xff); assert(!writes && bytes[L]==0x89); finish();
    healthy(); begin("one failed board-word read, both magic signatures valid");
    read_address=(uintptr_t)EECONFIG_KEYBOARD; read_len=4; read_at=1;
    keyboard_init(); assert(!erases && diffs(MAP,MACROS)>0 && !diffs(MACROS,EEPROM_SIZE)); finish();
    healthy(); boot("healthy arbitrary Fn including KC_NO, KC_TRNS, FFFF"); assert(!writes && !diffs(0,EEPROM_SIZE));
    assert(snowfox_host_profile_get(0)==1 && snowfox_host_profile_get(1)==2 && snowfox_rgb_idle_get()==4);
    begin("explicit Classic action"); raw(id_custom_set_value,0x43,1,id_custom_set_value); layout(SNOWFOX_FN_CLASSIC); assert_non_fn(); finish();
    boot("healthy Classic reboot"); assert(!writes); layout(SNOWFOX_FN_CLASSIC);
    begin("repeat Classic, GET, cancel Enhanced, SAVE"); raw(id_custom_set_value,0x43,1,id_custom_set_value);
    raw(id_custom_get_value,0x42,0,id_custom_get_value);
    raw(id_custom_set_value,0x44,0,id_custom_set_value);
    raw(id_custom_save,0x44,0,id_custom_save);
    assert(!writes); finish();
    begin("explicit Enhanced action"); raw(id_custom_set_value,0x44,1,id_custom_set_value); layout(SNOWFOX_FN_ENHANCED); assert_non_fn(); finish();
    boot("healthy Enhanced reboot"); assert(!writes); layout(SNOWFOX_FN_ENHANCED);
    healthy(); write_cell_direct(SNOWFOX_FN,0,0,0xaabb); begin("explicit Classic action fails second byte of first Fn cell"); write_fail=FN+1;
    raw(id_custom_set_value,0x43,1,id_unhandled);
    assert(writes==1 && attempts==2 && bytes[FN]==0 && bytes[FN+1]==before[FN+1]); assert_non_fn(); layout(SNOWFOX_FN_CUSTOM); finish();
    boot("reboot after torn explicit apply"); assert(!writes); layout(SNOWFOX_FN_CUSTOM);
    begin("retry explicit Classic"); raw(id_custom_set_value,0x43,1,id_custom_set_value); layout(SNOWFOX_FN_CLASSIC); assert_non_fn(); finish();
    healthy(); write_cell_direct(SNOWFOX_FN,0,0,0xaabb);
    begin("power cut after first explicit preset byte"); cut_after=1;
    if(!setjmp(cut)){raw(id_custom_set_value,0x43,1,id_custom_set_value); assert(0);}
    memcpy(before,original,sizeof(before)); before[FN]=0xaa; before[FN+1]=0xbb;
    finish(); assert(bytes[FN]==0 && bytes[FN+1]==0xbb); assert_non_fn();
    boot("reboot after explicit power cut"); assert(!writes); layout(SNOWFOX_FN_CUSTOM);
    healthy(); begin("VIA keymap only reset"); raw(id_dynamic_keymap_reset,0,0,id_dynamic_keymap_reset);
    assert(!diffs(0,MAP) && !diffs(MACROS,EEPROM_SIZE)); layout(SNOWFOX_FN_ENHANCED); finish();
    healthy(); begin("VIA EEPROM reset opcode on candidate"); raw(id_eeprom_reset,0,0,id_unhandled); assert(!writes); finish();
    healthy(); begin("full reset guard and physical action");
    keyrecord_t rec={.event={.pressed=true,.type=KEY_EVENT}};
    layer_on(SNOWFOX_FN); now=100; process_record_kb(SNOWFOX_RESET,&rec);
    now=3099; rec.event.pressed=false; process_record_kb(SNOWFOX_RESET,&rec); assert(!writes&&!reset_count);
    rec.event.pressed=true; process_record_kb(SNOWFOX_RESET,&rec); layer_off(SNOWFOX_FN);
    now+=3000; rec.event.pressed=false; process_record_kb(SNOWFOX_RESET,&rec); assert(!writes&&!reset_count);
    rec.event.pressed=true; layer_on(SNOWFOX_FN); process_record_kb(SNOWFOX_RESET,&rec);
    now+=3000; rec.event.pressed=false; process_record_kb(SNOWFOX_RESET,&rec); assert(reset_count==1 && erases==31);
    for(size_t i=0;i<sizeof(bytes);++i) assert(bytes[i]==255);
    layer_off(SNOWFOX_FN); finish();
    boot("post full explicit reset"); layout(SNOWFOX_FN_CLASSIC); macros_cleared();
    healthy(); begin("mapped QK_CLEAR_EEPROM press after boot");
    rec.event.pressed=true;
    assert(!process_quantum(QK_CLEAR_EEPROM,&rec)); assert(reset_count==2 && erases==31);
    finish(); boot("boot after mapped QK_CLEAR_EEPROM"); layout(SNOWFOX_FN_CLASSIC);
    healthy(); begin("healthy install, Bootmagic recovery key");
    boot_key=true;
    if(!setjmp(cut)){keyboard_init(); assert(0);}
    assert(dfu_count==1 && erases==31); finish();
    boot("boot after Bootmagic"); layout(SNOWFOX_FN_CLASSIC);
    legacy_fixtures();
    healthy(); write_cell_direct(SNOWFOX_FN,0,0,KC_LSFT);
    begin("held custom Fn modifier while applying Classic"); layer_on(SNOWFOX_FN);
    keypos_t pos={.row=0,.col=0};
    action_t press=store_or_get_action(true,pos);
    raw(id_custom_set_value,0x43,1,id_custom_set_value);
    action_t release=store_or_get_action(false,pos);
    assert(press.code!=release.code);
    printf("HOLD press_action=%04x release_action=%04x release_live_keycode=%04x\n",
           press.code,release.code,dynamic_keymap_get_keycode(SNOWFOX_FN,0,0)); finish();
    healthy(); write_cell_direct(SNOWFOX_FN,0,0,KC_LSFT);
    begin("held modifier release with cancelled preset");
    pos=(keypos_t){.row=0,.col=0};
    press=store_or_get_action(true,pos);
    raw(id_custom_set_value,0x43,0,id_custom_set_value);
    release=store_or_get_action(false,pos); assert(press.code==release.code && !writes);
    finish();
    puts("ALL ASSERTIONS PASSED");
}
void timer_init(void) {}
uint32_t timer_read32(void) {return now;}
void wait_ms(uint32_t ms) {}
void sync_timer_init(void) {}
void matrix_init(void) {}
uint8_t matrix_scan(void) {return 0;}
matrix_row_t matrix_get_row(uint8_t row) {return boot_key ? (matrix_row_t)-1 : 0;}
void host_init(void) {}
void host_task(void) {}
void led_init_ports(void) {}
void bluetooth_init(void) {}
void fake_rgb_init(void) {}
void keyboard_post_init_user(void) {}
void keyboard_post_init_quantum(void) {extern void keyboard_post_init_kb(void); keyboard_post_init_kb();}
void matrix_scan_user(void) {}
bool process_record_user(uint16_t code,keyrecord_t *rec) {return true;}
void raw_hid_send(uint8_t *data,uint8_t len) {}
void shutdown_quantum(bool dfu) {}
void mcu_reset(void) {++reset_count;}
static uint32_t recovery_word;
#define DFU_REQUEST recovery_word
static void NVIC_SystemReset(void) {++dfu_count; longjmp(cut,1);}
#define DFU_REQUEST_VALUE 0xDEADBEEFu
void bootloader_jump(void) {
    // The installed OpenKemove loader checks this reserved RAM word at reset.
    DFU_REQUEST = DFU_REQUEST_VALUE;
    NVIC_SystemReset();
}
void snowfox_radio_select(uint8_t slot,bool pair) {assert(0);}
void snowfox_radio_connect(void) {assert(0);}
void snowfox_radio_disconnect(void) {assert(0);}
void snowfox_radio_toggle_link(void) {assert(0);}
void snowfox_radio_slot_key(uint8_t slot,bool pressed) {assert(0);}
void snowfox_radio_keypress(void) {}
uint8_t snowfox_radio_slot(void) {return 0;}
uint8_t snowfox_radio_connected_slot(void) {return 0;}
const char *snowfox_radio_status(void) {return "";}
bool snowfox_usb_host_traffic(void) {return true;}
void snowfox_battery_hold(bool held,bool requires_fn) {}
void snowfox_profile_lighting_cancel(void) {}
void snowfox_profile_lighting_changed(uint8_t layer) {}
connection_host_t connection_get_host(void) {return CONNECTION_HOST_USB;}
void set_single_default_layer(uint8_t l) {default_layer_set((layer_state_t)1 << l);}
void set_single_persistent_default_layer(uint8_t l) {eeconfig_update_default_layer((layer_state_t)1 << l); set_single_default_layer(l);}
bool process_magic(uint16_t code,keyrecord_t *rec) {assert(0);}
void tap_code16(uint16_t code) {assert(0);}
uint8_t rgb_matrix_get_val(void) {return 0;}
uint8_t rgb_matrix_get_hue(void) {return 0;}
uint8_t rgb_matrix_get_sat(void) {return 0;}
uint8_t rgb_matrix_get_speed(void) {return 0;}
uint8_t rgb_matrix_is_enabled(void) {return true;}
void rgb_matrix_sethsv_noeeprom(uint8_t h,uint8_t s,uint8_t v) {assert(0);}
void rgb_matrix_enable_noeeprom(void) {assert(0);}
void rgb_matrix_disable_noeeprom(void) {assert(0);}
void rgb_matrix_mode_noeeprom(uint8_t mode) {assert(0);}
void rgb_matrix_set_speed_noeeprom(uint8_t speed) {assert(0);}
void rgb_matrix_toggle_noeeprom(void) {assert(0);}
