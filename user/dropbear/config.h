/* DaveOS hand-written Dropbear config (no autoconf). */
#ifndef DROPBEAR_DAVEOS_CONFIG_H_
#define DROPBEAR_DAVEOS_CONFIG_H_

#define BUNDLED_LIBTOM 1

#define DISABLE_ZLIB 1
#define DISABLE_PAM 1
#define DISABLE_UTMP 1
#define DISABLE_UTMPX 1
#define DISABLE_WTMP 1
#define DISABLE_WTMPX 1
#define DISABLE_LASTLOG 1
#define DISABLE_PUTUTLINE 1
#define DISABLE_PUTUTXLINE 1

/* Syslog is available. */
/* #undef DISABLE_SYSLOG */

#define HAVE_CRYPT 1
#define HAVE_CRYPT_H 1
#define HAVE_SHADOW_H 1
#define HAVE_GETSPNAM 1
#define HAVE_OPENPTY 1
#define HAVE_PTY_H 1
#define HAVE_FORK 1
#define HAVE_GETADDRINFO 1
#define HAVE_FREEADDRINFO 1
#define HAVE_GAI_STRERROR 1
#define HAVE_GETNAMEINFO 1
#define HAVE_GETGROUPLIST 1
/* Dropbear uses /dev/urandom (DaveOS provides it). getrandom needs
 * <sys/random.h>, which libc does not ship yet. */
/* #undef HAVE_GETRANDOM */
#define HAVE_GETPASS 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_PUTENV 1
#define HAVE_INTTYPES_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDIO_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_UNISTD_H 1
#define HAVE_NETDB_H 1
#define HAVE_NETINET_IN_H 1
#define HAVE_NETINET_TCP_H 1
#define HAVE_LIBGEN_H 1
#define HAVE_BASENAME 1

/* Provided by daveos_compat.c */
#define HAVE_DAEMON 1
#define HAVE_EXPLICIT_BZERO 1
#define HAVE_SETRESGID 1
#define HAVE_GETUSERSHELL 1

#define HAVE_STRUCT_SOCKADDR_STORAGE 1
#define HAVE_STRUCT_IN6_ADDR 1
#define HAVE_STRUCT_SOCKADDR_IN6 1
#define HAVE_STRUCT_ADDRINFO 1
#define HAVE_SOCKLEN_T 1
#define HAVE_AF_INET6 1
#define HAVE_IPV6 1

#define SELECT_TYPE_ARG1 int
#define SELECT_TYPE_ARG234 (fd_set *)
#define SELECT_TYPE_ARG5 (struct timeval *)

#define HAVE_DECL_HTOLE64 0

#endif /* DROPBEAR_DAVEOS_CONFIG_H_ */
