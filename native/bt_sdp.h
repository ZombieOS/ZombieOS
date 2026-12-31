#ifndef ZOS_BT_SDP_H
#define ZOS_BT_SDP_H
#include <stdint.h>
/* One SDP session per encrypted ACL link. */
void zos_bt_sdp_reset(void);
unsigned zos_bt_sdp_reply(const uint8_t *req,unsigned len,uint8_t *reply,unsigned mtu);
#endif
