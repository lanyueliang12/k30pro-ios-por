/*
 * The AppleBaseband bridge's half of the SDX55 driver, while that bridge is not ported yet.
 *
 * hakios.lmi_mdm.c reaches the modem through umi_bb_* (umi_baseband.h) once QRTR answers: it tells the
 * bridge the modem is up, hands it the QRTR packets and the downlink frames, and takes the uplink ones.
 * The bridge (hakios.alioth_baseband.cpp in the K40 repository) publishes AppleBaseband and the pdp_ip
 * interfaces; porting it is a later step. Until then these weak do-nothings let the transport's own
 * diagnostics (mdm_step=1..6) build and run: nothing is published, every poll finds nothing to send.
 *
 * Weak, so the real bridge's definitions win the moment it is added, without touching this file.
 * umi_rpmh_bcm_vote() is a BCM (bus clock manager) vote the modem wants before its link comes up; the
 * K40's umi_rpmh.c has the real one, ours does not yet -- a 0 says "not voted", and the log says so.
 */
#include <sys/types.h>
#include <stdint.h>

#include "umi_baseband.h"

__attribute__((weak)) void
umi_bb_publish(void)
{
}

__attribute__((weak)) void
umi_bb_modem_ready(void)
{
}

__attribute__((weak)) void
umi_bb_new_server(uint32_t service, uint32_t version_instance, uint32_t node, uint32_t port)
{
	(void)service; (void)version_instance; (void)node; (void)port;
}

__attribute__((weak)) void
umi_bb_del_server(uint32_t service, uint32_t node, uint32_t port)
{
	(void)service; (void)node; (void)port;
}

__attribute__((weak)) int
umi_bb_qrtr(uint32_t dst_port, uint32_t src_node, uint32_t src_port, const void *body, uint32_t size)
{
	(void)dst_port; (void)src_node; (void)src_port; (void)body; (void)size;
	return 0;
}

__attribute__((weak)) int
umi_bb_announce(uint32_t service, uint32_t version, uint32_t instance, uint32_t port)
{
	(void)service; (void)version; (void)instance; (void)port;
	return 0;
}

__attribute__((weak)) unsigned
umi_bb_poll(umi_bb_send_t send, umi_bb_release_t release)
{
	(void)send; (void)release;
	return 0;
}

__attribute__((weak)) void
umi_bb_link(uint32_t dl_max_size)
{
	(void)dl_max_size;
}

__attribute__((weak)) int
umi_bb_data_input(uint32_t mux, const uint8_t *ip, uint32_t length)
{
	(void)mux; (void)ip; (void)length;
	return 0;
}

__attribute__((weak)) uint32_t
umi_bb_data_take(uint8_t *mux, uint8_t *ip, uint32_t room)
{
	(void)mux; (void)ip; (void)room;
	return 0;
}

__attribute__((weak)) void
umi_bb_report(unsigned second)
{
	(void)second;
}

__attribute__((weak)) void
umi_bb_modem_lost(void)
{
}

/* umi_rpmh_bcm_vote: the K40's umi_rpmh.c makes the real one; ours is not ported yet. */
__attribute__((weak)) int
umi_rpmh_bcm_vote(const char *res, unsigned vote_x, unsigned vote_y)
{
	(void)res; (void)vote_x; (void)vote_y;
	return 0;
}