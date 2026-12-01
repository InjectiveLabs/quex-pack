// SPDX-License-Identifier: Apache-2.0
#include "route.h"
#include "mock_network.h"
#include "test.h"
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>

void test_route(void);

struct route_msg {
	struct nlmsghdr header;
	struct rtmsg route;
	struct rtattr dst_attr;
	uint32_t dst;
	struct rtattr oif_attr;
	int32_t oif;
	struct rtattr gateway_attr;
	uint32_t gateway;
};

#define WITHOUT_GATEWAY offsetof(struct route_msg, gateway_attr)
#define DUMP_REQUEST_LEN (sizeof(struct nlmsghdr) + sizeof(struct rtmsg))

static uint32_t ip(const char *text) { return inet_addr(text); }

static void kernel_route(uint8_t table, uint8_t scope, const char *dst, uint8_t dst_len,
                         const char *gateway, int32_t oif) {
	struct route_msg msg = {
	    .header = {.nlmsg_len = (uint32_t)(gateway ? sizeof msg : WITHOUT_GATEWAY),
	               .nlmsg_type = RTM_NEWROUTE,
	               .nlmsg_flags = NLM_F_MULTI},
	    .route = {.rtm_family = AF_INET,
	              .rtm_dst_len = dst_len,
	              .rtm_table = table,
	              .rtm_scope = scope,
	              .rtm_type = RTN_UNICAST},
	    .dst_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_DST},
	    .dst = ip(dst),
	    .oif_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_OIF},
	    .oif = oif,
	    .gateway_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_GATEWAY},
	    .gateway = gateway ? ip(gateway) : 0,
	};
	mock_network_send(&mock_network_incoming, &msg, msg.header.nlmsg_len);
}

static void kernel_done(void) {
	struct nlmsghdr msg = {.nlmsg_len = sizeof msg, .nlmsg_type = NLMSG_DONE};
	mock_network_send(&mock_network_incoming, &msg, sizeof msg);
}

static void kernel_ack(int error) {
	struct {
		struct nlmsghdr header;
		struct nlmsgerr reply;
	} msg = {.header = {.nlmsg_len = sizeof msg, .nlmsg_type = NLMSG_ERROR},
	         .reply = {.error = error}};
	mock_network_send(&mock_network_incoming, &msg, sizeof msg);
}

static void dhcp_routes(void) {
	kernel_route(RT_TABLE_LOCAL, RT_SCOPE_LINK, "10.146.15.255", 32, NULL, 2);
	kernel_route(RT_TABLE_MAIN, RT_SCOPE_LINK, "10.146.0.0", 20, NULL, 2);
	kernel_route(RT_TABLE_MAIN, RT_SCOPE_UNIVERSE, "0.0.0.0", 0, "10.146.0.1", 2);
	kernel_route(RT_TABLE_MAIN, RT_SCOPE_LINK, "172.17.0.0", 16, NULL, 3);
	kernel_done();
}

static void reset(void) {
	mock_network_reset(&mock_network_incoming);
	mock_network_reset(&mock_network_outgoing);
}

static void test_subnet_goes_through_gateway(void) {
	dhcp_routes();
	kernel_ack(0);
	kernel_ack(0);

	must(route_subnet_via_gateway() == 0, "route_subnet_via_gateway must succeed");
	must(mock_network_outgoing.len ==
	         DUMP_REQUEST_LEN + WITHOUT_GATEWAY + sizeof(struct route_msg),
	     "a dump and two route requests must be sent");

	struct route_msg to_gateway = {0};
	struct route_msg via_gateway = {0};
	mock_network_outgoing.read_len = DUMP_REQUEST_LEN;
	mock_network_recv(&mock_network_outgoing, &to_gateway, WITHOUT_GATEWAY);
	mock_network_recv(&mock_network_outgoing, &via_gateway, sizeof via_gateway);

	uint16_t replace = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE;
	must(to_gateway.header.nlmsg_type == RTM_NEWROUTE &&
	         to_gateway.header.nlmsg_flags == replace,
	     "the gateway route must be a replace request");
	must(to_gateway.dst == ip("10.146.0.1") && to_gateway.route.rtm_dst_len == 32,
	     "the gateway must get a host route");
	must(to_gateway.route.rtm_scope == RT_SCOPE_LINK && to_gateway.oif == 2,
	     "the gateway must stay attached to the device");

	must(via_gateway.header.nlmsg_type == RTM_NEWROUTE &&
	         via_gateway.header.nlmsg_flags == replace,
	     "the subnet route must be a replace request");
	must(via_gateway.dst == ip("10.146.0.0") && via_gateway.route.rtm_dst_len == 20,
	     "the subnet route must keep its prefix");
	must(via_gateway.gateway == ip("10.146.0.1") && via_gateway.oif == 2,
	     "the subnet must go through the gateway");
	must(via_gateway.route.rtm_table == RT_TABLE_MAIN &&
	         via_gateway.route.rtm_scope == RT_SCOPE_UNIVERSE,
	     "the subnet route must be a gateway route in the main table");
	reset();
}

static void test_no_default_route(void) {
	kernel_route(RT_TABLE_MAIN, RT_SCOPE_LINK, "10.146.0.0", 20, NULL, 2);
	kernel_done();

	must(route_subnet_via_gateway() == 0, "no default route must not be an error");
	must(mock_network_outgoing.len == DUMP_REQUEST_LEN, "no route must be changed");
	reset();
}

static void test_kernel_refuses(void) {
	dhcp_routes();
	kernel_ack(-EPERM);

	must(route_subnet_via_gateway() == -1, "a refused route request must fail");
	reset();
}

static void test_truncated_dump(void) {
	kernel_route(RT_TABLE_MAIN, RT_SCOPE_LINK, "10.146.0.0", 20, NULL, 2);

	must(route_subnet_via_gateway() == -1, "a dump without an end must fail");
	reset();

	struct nlmsghdr msg = {.nlmsg_len = 4096, .nlmsg_type = RTM_NEWROUTE};
	mock_network_send(&mock_network_incoming, &msg, sizeof msg);

	must(route_subnet_via_gateway() == -1, "a message longer than its datagram must fail");
	reset();
}

void test_route(void) {
	test_subnet_goes_through_gateway();
	test_no_default_route();
	test_kernel_refuses();
	test_truncated_dump();
}
