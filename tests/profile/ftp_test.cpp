/* Run the menu pump on loopback with temporary directories as Xbox drives.
 * The test driver owns stdin and stdout. No Xbox hardware is needed here. */
#define FTP_HOST_TEST
#define _CRT_SECURE_NO_WARNINGS
/* Desktop sprintf hides Xbox argument-width bugs. Route every format
 * used by the server through the real Xbox implementation instead. */
#include <stdio.h>
#include <stdarg.h>
#include <assert.h>
#include "ftp_format.h"
static int format_on_xbox(char *out,const char *format,...)
{
    va_list args;
    va_start(args,format);
    int result=xbox_format_test(0,out,(size_t)-1,format,NULL,args);
    va_end(args);
    return result;
}
#define sprintf format_on_xbox
#include "../../xbox/xbox_ftp.cpp"
#undef sprintf

int main()
{
    static_assert(sizeof(void *)==4, "Run the FTP checks with the Win32 compiler");
    char text[256];
    format_on_xbox(text,"type=%s;size=%lu;modify=%s; %s\r\n","dir",0UL,
                   "20261227000000","PS1Prof","Opening data connection");
    assert(!strcmp(text,"type=dir;size=0;modify=20261227000000; PS1Prof\r\n"));
    format_on_xbox(text,"%ld %lu %08lx %llu %lld %p %s",-32L,4294967295UL,
                   0x2aUL,4294967296ULL,-4294967296LL,(void *)0x1234,"end");
    assert(!strcmp(text,"-32 4294967295 0000002a 4294967296 -4294967296 1234 end"));
    HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
    DWORD start=GetTickCount();
    char code='i';
    for (;;) {
        if (code=='q' || GetTickCount()-start>60000) break;
        if (code=='i') xbox_ftp_start();
        if (code=='o') xbox_ftp_stop();
        if (server && (code=='d' || code=='u')) {
            test_link=(code=='u');
            server->checked=GetTickCount()-1000;
        }
        xbox_ftp_poll();
        if (code) {
            printf("%u %d %s\n",server && server->listener!=INVALID_SOCKET ?
                   port_of(server->listener) : 0,xbox_ftp_connected(),xbox_ftp_status());
            fflush(stdout);
        }
        code=0;
        DWORD available=0, got=0;
        if (!PeekNamedPipe(input,NULL,0,NULL,&available,NULL)) break;
        if (available && (!ReadFile(input,&code,1,&got,NULL) || !got)) break;
        Sleep(1);
    }
    xbox_ftp_stop();
    return 0;
}
