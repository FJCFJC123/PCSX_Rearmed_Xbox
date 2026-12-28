/* LAN FTP for the existing emulator menu. All sockets are nonblocking.
 * No threads or outstanding file I/O can outlive the menu. */
#ifdef FTP_HOST_TEST
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#else
#include <xtl.h>
#include "xbox_paths.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xbox_ftp.h"

namespace {
enum { CLIENTS = 3, PATH_CAP = MAX_PATH, BLOCK = 16384 };
enum Job { IDLE, LISTING, NAMES, MACHINE, DOWNLOAD, UPLOAD };
static const char drives[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ";
struct Client {
    SOCKET ctrl, passive, data;
    unsigned long peer;
    DWORD active, restart;
    int auth, failures, closing;
    char cwd[PATH_CAP], line[512], reply[512];
    int received, queued;
    Job job;
    HANDLE file, search;
    int nextDrive, started;
    char target[MAX_PATH], staging[MAX_PATH], rename_from[MAX_PATH];
    int sent, pending;
    char block[BLOCK];
};
struct Server {
    SOCKET listener;
    DWORD address, checked;
    Client clients[CLIENTS];
};
static Server *server;
static char status[80] = "FTP Off";
static int connected;
#ifdef FTP_HOST_TEST
static int test_link = 1;
static unsigned short controlPort;
#else
static const unsigned short controlPort = 21;
#endif

static int upper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
static bool eq(const char *a, const char *b)
{
    while (*a && upper(*a) == upper(*b)) { ++a; ++b; }
    return !*a && !*b;
}
static void close_socket(SOCKET &s)
{
    if (s != INVALID_SOCKET) { closesocket(s); s = INVALID_SOCKET; }
}
static void reset_client(Client &c)
{
    memset(&c, 0, sizeof(c));
    c.ctrl = c.passive = c.data = INVALID_SOCKET;
    c.file = c.search = INVALID_HANDLE_VALUE;
    strcpy(c.cwd, "/");
}
static void close_transfer(Client &c)
{
    close_socket(c.data);
    close_socket(c.passive);
    if (c.file != INVALID_HANDLE_VALUE) CloseHandle(c.file);
    if (c.search != INVALID_HANDLE_VALUE) FindClose(c.search);
    c.file = c.search = INVALID_HANDLE_VALUE;
    /* Only paths created by this connection with CREATE_NEW reach here. */
    if (c.staging[0]) DeleteFileA(c.staging);
    c.staging[0] = 0;
    c.job = IDLE;
    c.sent = c.pending = c.started = c.nextDrive = 0;
}
static void disconnect(Client &c)
{
    close_transfer(c);
    close_socket(c.ctrl);
    reset_client(c);
}
static void reply(Client &c, const char *text)
{
    int n = (int)strlen(text);
    if (c.queued + n + 2 > (int)sizeof(c.reply)) { disconnect(c); return; }
    memcpy(c.reply+c.queued, text, n);
    c.queued += n;
    c.reply[c.queued++] = '\r';
    c.reply[c.queued++] = '\n';
}
static void finish(Client &c, const char *message)
{
    close_transfer(c);
    reply(c, message);
}
static bool nonblock(SOCKET s)
{
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}
static SOCKET listen_on(unsigned short port)
{
    sockaddr_in a = {};
    a.sin_family = AF_INET;
#ifdef FTP_HOST_TEST
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
#endif
    a.sin_port = htons(port);
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return s;
    if (!nonblock(s) || bind(s, (sockaddr *)&a, sizeof(a)) || listen(s, CLIENTS))
        close_socket(s);
    return s;
}
static unsigned port_of(SOCKET s)
{
    sockaddr_in a;
    int n = sizeof(a);
    if (getsockname(s, (sockaddr *)&a, &n)) return 0;
    return ntohs(a.sin_port);
}
static void passive(Client &c, bool extended)
{
    close_transfer(c);
    c.passive = listen_on(0);
    unsigned port = c.passive == INVALID_SOCKET ? 0 : port_of(c.passive);
    if (!port) { finish(c, "425 Cannot open passive port"); return; }
    const unsigned char *ip = (const unsigned char *)&server->address;
    char msg[96];
    if (extended) sprintf(msg, "229 Entering Extended Passive Mode (|||%u|)", port);
    else sprintf(msg, "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u)",
                 ip[0],ip[1],ip[2],ip[3],port/256,port%256);
    reply(c,msg);
}

/* Only a single virtual drive letter can become a device name. Never
 * concatenate an FTP command with a native path or accept device syntax. */
static bool component(const char *s, int n)
{
    if (n <= 0 || n >= MAX_PATH || s[n-1]==' ' || s[n-1]=='.') return false;
    for (int i=0;i<n;i++)
        if ((unsigned char)s[i] < 32 || (unsigned char)s[i] == 127 ||
            strchr("\\/:\"*?<>|",s[i])) return false;
    return true;
}
static bool resolve(const char *cwd, const char *arg, char *out)
{
    strcpy(out, *arg=='/' ? "/" : cwd);
    while (*arg) {
        if (*arg=='/') { ++arg; continue; }
        const char *start = arg;
        while (*arg && *arg!='/') ++arg;
        int n = (int)(arg-start);
        if (n==1 && start[0]=='.') continue;
        if (n==2 && start[0]=='.' && start[1]=='.') {
            char *end = strrchr(out,'/');
            if (end==out) out[1]=0;
            else *end=0;
            continue;
        }
        int pos = (int)strlen(out);
        if (!component(start,n) || pos+1+n>=PATH_CAP) return false;
        if (pos==1) {
            int drive=upper(*start);
            if (n!=1 || !strchr(drives,drive)) return false;
            out[1]=(char)drive; out[2]=0;
        } else {
            out[pos++]='/';
            memcpy(out+pos,start,n);
            out[pos+n]=0;
        }
    }
    return true;
}
static bool native(const char *path, char *out)
{
    if (!path[1]) { *out=0; return true; }
    out[0]=path[1];
#ifdef FTP_HOST_TEST
    int i=1; /* Test drives are directories below the test process's cwd. */
#else
    out[1]=':';
    int i=2;
#endif
    out[i++]='\\';
    const char *s = path+2;
    if (*s) ++s;
    while (*s) {
#ifdef FTP_HOST_TEST
        if (*s=='/') {
            out[i]=0;
            if (GetFileAttributesA(out)&FILE_ATTRIBUTE_REPARSE_POINT) return false;
        }
#endif
        out[i++]= *s=='/' ? '\\' : *s;
        ++s;
    }
    out[i]=0;
#ifdef FTP_HOST_TEST
    DWORD attrs=GetFileAttributesA(out);
    if (attrs!=INVALID_FILE_ATTRIBUTES && (attrs&FILE_ATTRIBUTE_REPARSE_POINT)) return false;
#endif
    return true;
}
static bool directory(const char *p)
{
    if (!*p) return true;
    DWORD a=GetFileAttributesA(p);
    return a!=0xffffffffu && (a&FILE_ATTRIBUTE_DIRECTORY)!=0;
}
/* Only the virtual root and the drive entries are synthetic. The underlying
 * volume decides whether ordinary file and directory operations are allowed. */
static bool entry(const char *path)
{
    return path[1] && path[2]=='/';
}
static bool uploading(const char *file)
{
    for (int i=0;i<CLIENTS;++i) {
        const Client &c=server->clients[i];
        if (c.job==UPLOAD && eq(file,c.target)) return true;
    }
    return false;
}
static bool start_upload(Client &c)
{
    if (directory(c.target) || uploading(c.target)) return false;
    int pos=(int)(strrchr(c.target,'\\')-c.target)+1;
    if (pos+(int)sizeof("ftp000000000.tmp")>MAX_PATH) return false;
    for (int attempt=0;attempt<4;attempt++) {
        char tmp[MAX_PATH];
        memcpy(tmp,c.target,pos);
        sprintf(tmp+pos,"ftp%08lx%u.tmp",(unsigned long)GetTickCount(),(unsigned)attempt);
        HANDLE f=CreateFileA(tmp,GENERIC_WRITE,0,NULL,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,NULL);
        if (f!=INVALID_HANDLE_VALUE) {
            c.file=f;
            strcpy(c.staging,tmp);
            return true;
        }
        if (GetLastError()!=ERROR_FILE_EXISTS && GetLastError()!=ERROR_ALREADY_EXISTS) break;
    }
    return false;
}
static void stamp(const FILETIME &ft, char *out, bool machine)
{
    static const char *const months[]={"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    SYSTEMTIME t={};
    if (!FileTimeToSystemTime(&ft,&t) || t.wMonth<1 || t.wMonth>12 || t.wYear<1980 || t.wYear>9999) {
        strcpy(out,machine?"19800101000000":"Jan 01  1980");
        return;
    }
    if (machine) sprintf(out,"%04u%02u%02u%02u%02u%02u",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond);
    else sprintf(out,"%s %02u  %04u",months[t.wMonth-1],t.wDay,t.wYear);
}
static bool staging_file(const char *p)
{
    for (int i=0;i<CLIENTS;i++)
        if (server->clients[i].staging[0] && eq(p,server->clients[i].staging)) return true;
    return false;
}
/* Limit directory iteration as well as socket work on every menu frame. */
static int listing(Client &c)
{
    char path[MAX_PATH+4], name[2]={0,0};
    for (int i=0;i<24;i++) {
        WIN32_FIND_DATAA fd={};
        const char *n;
        bool dir;
        if (!c.target[0]) {
            if (!drives[c.nextDrive]) return 0;
            name[0]=drives[c.nextDrive++];
            char root[3]={'/',name[0],0};
            if (!native(root,path) || !directory(path)) continue;
            dir=true; n=name;
        } else {
            if (!c.started) {
                c.started=1;
                sprintf(path,"%s%s*",c.target,c.target[strlen(c.target)-1]=='\\'?"":"\\");
                c.search=FindFirstFileA(path,&fd);
                if (c.search==INVALID_HANDLE_VALUE) {
                    DWORD e=GetLastError();
                    return (e==ERROR_FILE_NOT_FOUND || e==ERROR_NO_MORE_FILES)?0:-1;
                }
            } else if (!FindNextFileA(c.search,&fd))
                return GetLastError()==ERROR_NO_MORE_FILES?0:-1;
            n=fd.cFileName;
            if (!component(n,(int)strlen(n))) continue;
            dir=(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=0;
            if (!dir && strlen(c.target)+strlen(n)+2<=sizeof(path)) {
                sprintf(path,"%s%s%s",c.target,c.target[strlen(c.target)-1]=='\\'?"":"\\",n);
                if (staging_file(path)) continue;
            }
        }
        if (dir) fd.nFileSizeLow=0;
        char *row=c.block+c.pending;
        char when[32];
        stamp(fd.ftLastWriteTime,when,c.job==MACHINE);
        if (c.job==NAMES) c.pending+=sprintf(row,"%s\r\n",n);
        else if (c.job==MACHINE)
            c.pending+=sprintf(row,"type=%s;size=%lu;modify=%s; %s\r\n",
                              dir?"dir":"file",fd.nFileSizeLow,when,n);
        else {
            const char *mode=dir ? "drwxrwxrwx" :
                (fd.dwFileAttributes&FILE_ATTRIBUTE_READONLY) ? "-r--r--r--" : "-rw-rw-rw-";
            c.pending+=sprintf(row,"%s 1 xbox xbox %lu %s %s\r\n",mode,fd.nFileSizeLow,when,n);
        }
    }
    return 1;
}
static void command(Client &c, char *cmd)
{
    char *arg=strchr(cmd,' ');
    if (arg) { *arg++=0; while (*arg==' ') ++arg; }
    else arg=cmd+strlen(cmd);
    char msg[384], path[PATH_CAP], file[MAX_PATH];
    if (!eq(cmd,"RNTO")) c.rename_from[0]=0;
    if (eq(cmd,"QUIT")) {
        close_transfer(c); reply(c,"221 Goodbye"); c.closing=1; return;
    }
    if (eq(cmd,"ABOR")) { finish(c,"226 Transfer aborted"); c.restart=0; return; }
    if (eq(cmd,"NOOP")) { reply(c,"200 OK"); return; }
    if (c.job!=IDLE) { reply(c,"450 Transfer in progress"); return; }
    if (eq(cmd,"FEAT")) { reply(c,"211-Features\r\n EPSV\r\n PASV\r\n SIZE\r\n MDTM\r\n REST STREAM\r\n MLST type*;size*;modify*;\r\n211 End"); return; }
    if (eq(cmd,"SYST")) { reply(c,"215 UNIX Type: L8"); return; }
    if (eq(cmd,"AUTH")) { reply(c,"502 Plain FTP only"); return; }
    if (eq(cmd,"USER")) {
        close_transfer(c); c.restart=0; strcpy(c.cwd,"/");
        c.auth=eq(arg,"xbox") ? 1 : 0;
        reply(c,"331 Password required"); return;
    }
    if (eq(cmd,"PASS")) {
        if (c.auth==1 && !strcmp(arg,"xbox")) { c.auth=2; reply(c,"230 Logged in"); }
        else { c.auth=0; if (++c.failures>=3) c.closing=1; reply(c,"530 Login failed"); }
        return;
    }
    if (c.auth!=2) { reply(c,"530 Login required"); return; }
    if (eq(cmd,"TYPE")) {
        reply(c,eq(arg,"A") || eq(arg,"I") || eq(arg,"L 8") ? "200 Type set" : "504 Unsupported type"); return;
    }
    if (eq(cmd,"PWD") || eq(cmd,"XPWD")) {
        sprintf(msg,"257 \"%s\"",c.cwd); reply(c,msg); return;
    }
    if (eq(cmd,"PASV") || eq(cmd,"EPSV")) {
        if (eq(cmd,"EPSV") && *arg && !eq(arg,"1")) reply(c,"522 Use IPv4");
        else passive(c,eq(cmd,"EPSV"));
        return;
    }
    if (eq(cmd,"REST")) {
        DWORD value=0;
        if (!*arg) { reply(c,"501 Offset required"); return; }
        for (;*arg;arg++) {
            unsigned digit=*arg-'0';
            if (digit>9 || value>(0x7fffffffu-digit)/10) { reply(c,"501 Bad offset"); return; }
            value=value*10+digit;
        }
        c.restart=value; reply(c,"350 Restart position accepted"); return;
    }
    const bool list=eq(cmd,"MLSD") || eq(cmd,"LIST") || eq(cmd,"NLST");
    if (list && *arg=='-') {
        while (*arg && *arg!=' ') ++arg;
        while (*arg==' ') ++arg;
    }
    if (eq(cmd,"CDUP")) arg=(char *)"..";
    if (!resolve(c.cwd,arg,path) || !native(path,file) || staging_file(file)) {
        finish(c,"550 Invalid path"); return;
    }
    if (eq(cmd,"CWD") || eq(cmd,"XCWD") || eq(cmd,"CDUP")) {
        if (!directory(file)) reply(c,"550 Directory unavailable");
        else { strcpy(c.cwd,path); reply(c,"250 Directory changed"); }
        return;
    }
    if (eq(cmd,"MKD") || eq(cmd,"XMKD")) {
        if (!*arg || !entry(path) || uploading(file) || !CreateDirectoryA(file,NULL)) reply(c,"550 Cannot create directory");
        else { sprintf(msg,"257 \"%s\" created",path); reply(c,msg); }
        return;
    }
    if (eq(cmd,"RNFR")) {
        if (!*arg || !entry(path) || uploading(file) || GetFileAttributesA(file)==0xffffffffu)
            reply(c,"550 Cannot rename entry");
        else { strcpy(c.rename_from,file); reply(c,"350 Send RNTO"); }
        return;
    }
    if (eq(cmd,"RNTO")) {
        if (!c.rename_from[0]) reply(c,"503 Send RNFR first");
        else if (!*arg || !entry(path) || uploading(file) || uploading(c.rename_from) ||
                 !MoveFileA(c.rename_from,file)) reply(c,"550 Rename failed");
        else reply(c,"250 Renamed");
        c.rename_from[0]=0;
        return;
    }
    if (eq(cmd,"DELE") || eq(cmd,"RMD") || eq(cmd,"XRMD")) {
        bool ok=*arg && entry(path) && !uploading(file) &&
            (eq(cmd,"DELE") ? DeleteFileA(file) : RemoveDirectoryA(file));
        reply(c,ok ? "250 Removed" : "550 Cannot remove entry");
        return;
    }
    if (eq(cmd,"SIZE") || eq(cmd,"MDTM") || eq(cmd,"MLST")) {
        WIN32_FIND_DATAA fd={};
        if (entry(path)) {
            HANDLE h=FindFirstFileA(file,&fd);
            if (h==INVALID_HANDLE_VALUE) { reply(c,"550 File unavailable"); return; }
            FindClose(h);
        } else {
            if (!directory(file)) { reply(c,"550 Directory unavailable"); return; }
            fd.dwFileAttributes=FILE_ATTRIBUTE_DIRECTORY;
        }
        if (fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) fd.nFileSizeLow=0;
        char when[32]; stamp(fd.ftLastWriteTime,when,true);
        bool dir=(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY)!=0;
        if (eq(cmd,"MLST")) sprintf(msg,"250-Entry\r\n type=%s;size=%lu;modify=%s; %s\r\n250 End",
                                     dir?"dir":"file",fd.nFileSizeLow,when,path);
        else if (dir) { reply(c,"550 Expected a file"); return; }
        else if (eq(cmd,"SIZE")) sprintf(msg,"213 %lu",fd.nFileSizeLow);
        else sprintf(msg,"213 %s",when);
        reply(c,msg); return;
    }
    if (!list && !eq(cmd,"RETR") && !eq(cmd,"STOR")) { reply(c,"502 Command not supported"); return; }
    if (c.data==INVALID_SOCKET && c.passive==INVALID_SOCKET) { reply(c,"425 Use PASV or EPSV"); return; }
    DWORD offset=c.restart;
    c.restart=0;
    strcpy(c.target,file);
    if (list) {
        if (!directory(file)) { finish(c,"550 Directory unavailable"); return; }
        c.job=eq(cmd,"MLSD") ? MACHINE : eq(cmd,"NLST") ? NAMES : LISTING;
    } else if (eq(cmd,"RETR")) {
        if (!*arg || !entry(path) || directory(file)) { finish(c,"550 Expected a file"); return; }
        c.file=CreateFileA(file,GENERIC_READ,FILE_SHARE_READ,NULL,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,NULL);
        if (c.file==INVALID_HANDLE_VALUE) { finish(c,"550 Cannot open file"); return; }
        if (offset && (offset>GetFileSize(c.file,NULL) || SetFilePointer(c.file,(LONG)offset,NULL,FILE_BEGIN)!=offset)) {
            finish(c,"551 Invalid offset"); return;
        }
        c.job=DOWNLOAD;
    } else {
        if (!*arg || offset || !entry(path) || !start_upload(c)) {
            finish(c,"550 Cannot start upload"); return;
        }
        c.job=UPLOAD;
    }
    reply(c,"150 Opening data connection");
}
static void transfer(Client &c, DWORD now)
{
    /* Keep both memory use and work per menu tick bounded. */
    if (c.job==IDLE || c.data==INVALID_SOCKET) return;
    for (int i=0;i<8;i++) {
        DWORD n=0;
        if (c.job==UPLOAD) {
            int got=recv(c.data,c.block,BLOCK,0);
            if (got==SOCKET_ERROR) {
                if (WSAGetLastError()!=WSAEWOULDBLOCK) finish(c,"426 Upload interrupted");
                return;
            }
            if (got==0) {
                bool ok=FlushFileBuffers(c.file)!=0;
                if (!CloseHandle(c.file)) ok=false;
                c.file=INVALID_HANDLE_VALUE;
                /* Publish a complete upload in one same-volume rename. Keep
                 * the original intact on abort, disconnect or disk errors. */
                if (!ok || !MoveFileExA(c.staging,c.target,MOVEFILE_REPLACE_EXISTING)) {
                    finish(c,"451 Cannot commit file"); return;
                }
                c.staging[0]=0;
                finish(c,"226 Upload complete"); return;
            }
            if (!WriteFile(c.file,c.block,got,&n,NULL) || n!=(DWORD)got) {
                finish(c,"452 Write failed"); return;
            }
            c.active=now;
            continue;
        }
        if (!c.pending) {
            if (c.job==DOWNLOAD) {
                if (!ReadFile(c.file,c.block,BLOCK,&n,NULL)) { finish(c,"451 Read failed"); return; }
                if (!n) { finish(c,"226 Transfer complete"); return; }
                c.pending=(int)n;
            } else {
                int r=c.started<0 ? 0 : listing(c);
                if (r<0) { finish(c,"451 Directory read failed"); return; }
                if (!r) c.started=-1;
                if (!c.pending) {
                    if (!r) finish(c,"226 Directory sent");
                    return;
                }
            }
        }
        int sent=send(c.data,c.block+c.sent,c.pending-c.sent,0);
        if (sent<=0) {
            if (!sent || WSAGetLastError()!=WSAEWOULDBLOCK) finish(c,"426 Download interrupted");
            return;
        }
        c.active=now;
        c.sent+=sent;
        if (c.sent==c.pending) {
            c.sent=c.pending=0;
            if (c.job!=DOWNLOAD) return;
        }
    }
}
static void pump(Client &c, DWORD now)
{
    if (c.ctrl==INVALID_SOCKET) return;
    DWORD elapsed=now-c.active;
    if (elapsed>300000 || (c.auth!=2 && elapsed>30000)) { disconnect(c); return; }
    if (elapsed>45000 && (c.passive!=INVALID_SOCKET || c.data!=INVALID_SOCKET)) {
        if (c.job!=IDLE) finish(c,"426 Data connection timed out");
        else close_transfer(c);
    }
    if (c.passive!=INVALID_SOCKET) {
        sockaddr_in remote;
        int n=sizeof(remote);
        SOCKET s=accept(c.passive,(sockaddr *)&remote,&n);
        if (s!=INVALID_SOCKET) {
            if (remote.sin_addr.s_addr!=c.peer || !nonblock(s)) close_socket(s);
            else { c.data=s; close_socket(c.passive); c.active=now; }
        } else if (WSAGetLastError()!=WSAEWOULDBLOCK) finish(c,"425 Cannot accept data connection");
    }
    if (!c.queued && !c.closing) {
        if (!memchr(c.line,'\n',c.received)) {
            int got=recv(c.ctrl,c.line+c.received,(int)sizeof(c.line)-c.received,0);
            if (!got || (got==SOCKET_ERROR && WSAGetLastError()!=WSAEWOULDBLOCK)) { disconnect(c); return; }
            if (got>0) {
                if (memchr(c.line+c.received,0,got)) { disconnect(c); return; }
                c.received+=got;
            }
        }
        char *e=(char *)memchr(c.line,'\n',c.received);
        if (e) {
            int used=(int)(e-c.line)+1;
            if (e>c.line && e[-1]=='\r') --e;
            *e=0;
            command(c,c.line);
            if (c.ctrl==INVALID_SOCKET) return;
            c.received-=used;
            memmove(c.line,c.line+used,c.received);
            c.active=now;
        } else if (c.received==(int)sizeof(c.line)) { disconnect(c); return; }
    }
    if (c.queued) {
        int n=send(c.ctrl,c.reply,c.queued,0);
        if (n<=0) {
            if (!n || WSAGetLastError()!=WSAEWOULDBLOCK) disconnect(c);
            return;
        }
        c.queued-=n;
        memmove(c.reply,c.reply+n,c.queued);
        if (c.queued) return;
    }
    if (c.closing) { disconnect(c); return; }
    transfer(c,now);
}
static void offline()
{
    close_socket(server->listener);
    for (int i=0;i<CLIENTS;i++) disconnect(server->clients[i]);
    connected=0;
    server->address=0;
}
static void address_check()
{
    DWORD ip=0;
#ifdef FTP_HOST_TEST
    if (test_link) ip=htonl(INADDR_LOOPBACK);
#else
    XNADDR a={};
    DWORD flags=XNetGetTitleXnAddr(&a);
    if ((XNetGetEthernetLinkStatus()&XNET_ETHERNET_LINK_ACTIVE) &&
        (flags&(XNET_GET_XNADDR_DHCP|XNET_GET_XNADDR_STATIC|XNET_GET_XNADDR_PPPOE)))
        ip=a.ina.s_addr;
#endif
    if (ip!=server->address) offline();
    if (!ip) { strcpy(status,"FTP   Waiting for network"); return; }
    if (server->listener==INVALID_SOCKET) {
        server->listener=listen_on(controlPort);
        if (server->listener==INVALID_SOCKET) {
            sprintf(status,"FTP   Listen error %d",WSAGetLastError()); return;
        }
        server->address=ip;
    }
}
} /* namespace */

extern "C" const char *xbox_ftp_status(void) { return status; }
extern "C" int xbox_ftp_connected(void) { return connected; }

extern "C" void xbox_ftp_stop(void)
{
    if (server) {
        offline();
#ifndef FTP_HOST_TEST
        xbox_paths_ftp_drives(0);
#endif
        free(server); server=NULL;
        WSACleanup();
#ifndef FTP_HOST_TEST
        XNetCleanup();
#endif
    }
    strcpy(status,"FTP Off");
}

extern "C" void xbox_ftp_start(void)
{
    if (server) return;
    strcpy(status,"FTP   Network unavailable");
#ifndef FTP_HOST_TEST
    /* Use the console's saved network configuration. No config writes.
     * Permit ordinary LAN clients with the RXDK xnet library. */
    XNetStartupParams options={};
    options.cfgSizeOfStruct=sizeof(options);
    options.cfgFlags=XNET_STARTUP_BYPASS_SECURITY;
    options.cfgPrivatePoolSizeInPages=40;
    options.cfgSockDefaultRecvBufsizeInK=48;
    options.cfgSockDefaultSendBufsizeInK=32;
    if (XNetStartup(&options)) return;
#endif
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2,2),&wsa)) {
#ifndef FTP_HOST_TEST
        XNetCleanup();
#endif
        return;
    }
    server=(Server *)calloc(1,sizeof(Server));
    if (!server) {
        WSACleanup();
#ifndef FTP_HOST_TEST
        XNetCleanup();
#endif
        strcpy(status,"FTP   Out of memory"); return;
    }
    server->listener=INVALID_SOCKET;
    for (int i=0;i<CLIENTS;++i) reset_client(server->clients[i]);
#ifndef FTP_HOST_TEST
    xbox_paths_ftp_drives(1);
#endif
    server->checked=GetTickCount()-1000;
    xbox_ftp_poll();
}

extern "C" void xbox_ftp_poll(void)
{
    if (!server) return;
    DWORD now=GetTickCount();
    if (now-server->checked>=1000) {
        server->checked=now;
        address_check();
    }
    if (server->listener==INVALID_SOCKET) return;
    sockaddr_in remote;
    int len=sizeof(remote);
    SOCKET s=accept(server->listener,(sockaddr *)&remote,&len);
    if (s!=INVALID_SOCKET) {
        if (nonblock(s)) {
            for (int i=0;i<CLIENTS;i++) {
                Client &c=server->clients[i];
                if (c.ctrl!=INVALID_SOCKET) continue;
                c.ctrl=s; c.peer=remote.sin_addr.s_addr; c.active=now;
                reply(c,"220 PS1 Xbox FTP ready");
                s=INVALID_SOCKET; break;
            }
            if (s!=INVALID_SOCKET) {
                const char busy[]="421 Server busy\r\n";
                send(s,busy,sizeof(busy)-1,0);
            }
        }
        close_socket(s);
    } else if (WSAGetLastError()!=WSAEWOULDBLOCK) {
        offline(); strcpy(status,"FTP   Reconnecting"); return;
    }
    connected=0;
    bool busy=false;
    for (int i=0;i<CLIENTS;i++) {
        Client &c=server->clients[i];
        pump(c,now);
        if (c.auth==2) connected=1;
        if (c.job!=IDLE) busy=true;
    }
    const unsigned char *a=(const unsigned char *)&server->address;
    sprintf(status,"FTP   %u.%u.%u.%u   %s",a[0],a[1],a[2],a[3],
            busy?"Transferring":connected?"Connected":"Not connected");
}
