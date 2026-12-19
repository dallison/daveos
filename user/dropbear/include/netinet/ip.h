/* Minimal stub so Dropbear's includes.h compiles on DaveOS. */
#ifndef DAVEOS_NETINET_IP_H_
#define DAVEOS_NETINET_IP_H_

#include <netinet/in.h>

#ifndef IP_TOS
#define IP_TOS 1
#endif

#endif /* DAVEOS_NETINET_IP_H_ */
