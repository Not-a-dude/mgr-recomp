#include <stdint.h>
__declspec(dllimport) void *__stdcall GetStdHandle(uint32_t);
__declspec(dllimport) int __stdcall WriteFile(void*,const void*,uint32_t,uint32_t*,void*);
__declspec(dllimport) void __stdcall ExitProcess(uint32_t);
volatile uint32_t game_fixture_status=1;
void mainCRTStartup(void) {
 const char ok[]="Wine full-game ELF catalog fixture passed\r\n";
 const char fail[]="Wine full-game ELF catalog fixture FAILED\r\n";
 uint32_t written=0, result=game_fixture_status;
 WriteFile(GetStdHandle((uint32_t)-11),result?fail:ok,result?sizeof(fail)-1:sizeof(ok)-1,&written,0);
 ExitProcess(result);
}
