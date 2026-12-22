#include <stdio.h>
#include <string.h>
#define CONFIG_CHIP_SAMV71 1 /* test the 1 MiB SAMV71 gate */
#include "../recovery.h"
static int pass=0, fail=0;
#define T(name,cond) do{ if(cond){pass++;printf("PASS %s\n",name);}else{fail++;printf("FAIL %s\n",name);} }while(0)
int main(void){
  const unsigned char good_id[8]={'S','I','D','I','U','P','G',0};
  const unsigned char bad_id[8]={'M','N','M','G','U','P','G',0};
  const unsigned char nonul[8]={'S','I','D','I','U','P','G','X'};
  /* size gate */
  T("size stock 275104 ok", fw_rom_size_ok(275104));
  T("size 1MiB exact ok", fw_rom_size_ok(1024*1024));
  T("size 1MiB+1 rejected", !fw_rom_size_ok(1024*1024+1));
  T("size 0 rejected", !fw_rom_size_ok(0));
  T("size 4GiB-1 rejected", !fw_rom_size_ok(0xFFFFFFFFu));
  T("size non-512-multiple ok (stock mod160)", fw_rom_size_ok(275104) && 275104%512==160);
  /* header fields */
  T("header stock ok", fw_header_fields_ok(good_id,"SIDIUPG",0,275104,275616,512));
  T("header wrong FW_ID rejected", !fw_header_fields_ok(bad_id,"SIDIUPG",0,275104,275616,512));
  T("header id no NUL rejected", !fw_header_fields_ok(nonul,"SIDIUPG",0,275104,275616,512));
  T("header base!=0 rejected", !fw_header_fields_ok(good_id,"SIDIUPG",0x400000,275104,275616,512));
  T("header oversize rejected", !fw_header_fields_ok(good_id,"SIDIUPG",0,1024*1024+512,1024*1024+1024,512));
  T("header size/file mismatch rejected", !fw_header_fields_ok(good_id,"SIDIUPG",0,275104,275000,512));
  T("header file smaller than header rejected", !fw_header_fields_ok(good_id,"SIDIUPG",0,100,400,512));
  T("header zero rom rejected", !fw_header_fields_ok(good_id,"SIDIUPG",0,0,512,512));
  /* recovery decision: write only with all four */
  T("decide nothing -> skip", recovery_decide(0,0,0,0)==RECOVERY_SKIP);
  T("decide file only -> skip", recovery_decide(0,1,1,1)==RECOVERY_SKIP);
  T("decide button only -> skip", recovery_decide(1,0,0,0)==RECOVERY_SKIP);
  T("decide button+file invalid -> skip", recovery_decide(1,1,0,1)==RECOVERY_SKIP);
  T("decide button+file valid no confirm -> wait", recovery_decide(1,1,1,0)==RECOVERY_WAIT_CONFIRM);
  T("decide all -> write", recovery_decide(1,1,1,1)==RECOVERY_WRITE);
  T("decide confirm w/o button -> skip", recovery_decide(0,1,1,1)==RECOVERY_SKIP);
  printf("%d/%d PASS\n",pass,pass+fail);
  return fail?1:0;
}
