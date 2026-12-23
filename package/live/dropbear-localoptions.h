// Options of the live access server (scripts/build-live-access.py): root only, the one public key compiled in, no passwords.
#define DROPBEAR_SVR_PASSWORD_AUTH 0
#define DROPBEAR_SVR_PAM_AUTH 0
#define DROPBEAR_SVR_PUBKEY_AUTH 1
#define DROPBEAR_SVR_PUBKEY_OPTIONS 0
#define DROPBEAR_SVR_AGENTFWD 0
#define DROPBEAR_SVR_REMOTETCPFWD 0
#define DROPBEAR_SVR_LOCALTCPFWD 1   // debugserver
#define DROPBEAR_REEXEC 0
#define DROPBEAR_RSA 0
#define DROPBEAR_ECDSA 0
#define DROPBEAR_SK_KEYS 0
#define DROPBEAR_DH_GROUP14_SHA256 0
#define DROPBEAR_SFTPSERVER 0
#define DO_MOTD 0
#define MAX_AUTH_TRIES 3
#define MAX_UNAUTH_PER_IP 20       // many commands started at once from one PC
#define DEFAULT_KEEPALIVE 30
#define DEFAULT_RECV_WINDOW 1048576
#define DEFAULT_ROOT_PATH "/usr/sbin:/usr/bin:/sbin:/bin:/private/var/db/unixnu/live/bin"
#define DROPBEAR_PIDFILE "/private/var/run/unixnu-live.pid"
#ifndef LIVE_SHELL
#define LIVE_SHELL "/usr/libexec/unixnu-sh"
#endif
#ifndef LIVE_UID
#define LIVE_UID 0
#endif
