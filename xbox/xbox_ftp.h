/* Menu-only FTP transfers. Called on the existing GUI thread. */
#ifndef XBOX_FTP_H
#define XBOX_FTP_H
#ifdef __cplusplus
extern "C" {
#endif

void xbox_ftp_start(void);
void xbox_ftp_poll(void);
void xbox_ftp_stop(void);
const char *xbox_ftp_status(void);
int xbox_ftp_connected(void);

#ifdef __cplusplus
}
#endif
#endif
