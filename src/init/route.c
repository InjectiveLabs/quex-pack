// SPDX-License-Identifier: Apache-2.0
#include "route.h"
#include "utils.h"
#include <arpa/inet.h>
#include <errno.h> // IWYU pragma: keep
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

enum { MAX_SUBNETS = 8 };

struct route {
	uint32_t dst;
	uint32_t gateway;
	int32_t oif;
	uint8_t dst_len;
};

struct routes {
	struct route gateway;
	bool has_gateway;
	struct route subnets[MAX_SUBNETS];
	ptrdiff_t subnets_len;
};

struct route_request {
	struct nlmsghdr header;
	struct rtmsg route;
	struct rtattr dst_attr;
	uint32_t dst;
	struct rtattr oif_attr;
	int32_t oif;
	struct rtattr gateway_attr;
	uint32_t gateway;
};

static size_t aligned(size_t len) { return (len + 3U) & ~(size_t)3U; }

static uint32_t prefix_mask(uint8_t len) { return len == 0 ? 0 : htonl(UINT32_MAX << (32U - len)); }

static bool in_subnet(uint32_t addr, const struct route *subnet) {
	return ((addr ^ subnet->dst) & prefix_mask(subnet->dst_len)) == 0;
}

static int parse_route(const uint8_t *payload, size_t len, struct routes *out) {
	struct rtmsg rtm;
	if (len < sizeof rtm) {
		return -1;
	}
	memcpy(&rtm, payload, sizeof rtm);

	struct route route = {.dst_len = rtm.rtm_dst_len};
	uint32_t table = rtm.rtm_table;
	bool via_gateway = false;
	for (size_t off = aligned(sizeof rtm); off < len;) {
		struct rtattr attr;
		if (len - off < sizeof attr) {
			return -1;
		}
		memcpy(&attr, payload + off, sizeof attr);
		if (attr.rta_len < sizeof attr || attr.rta_len > len - off) {
			return -1;
		}
		const uint8_t *value = payload + off + sizeof attr;
		if (attr.rta_len == sizeof attr + 4) {
			switch (attr.rta_type) {
			case RTA_DST:
				memcpy(&route.dst, value, 4);
				break;
			case RTA_GATEWAY:
				memcpy(&route.gateway, value, 4);
				via_gateway = true;
				break;
			case RTA_OIF:
				memcpy(&route.oif, value, 4);
				break;
			case RTA_TABLE:
				memcpy(&table, value, 4);
				break;
			default:
				break;
			}
		}
		off += aligned(attr.rta_len);
	}

	if (rtm.rtm_family != AF_INET || table != RT_TABLE_MAIN || rtm.rtm_type != RTN_UNICAST) {
		return 0;
	}
	if (via_gateway && route.dst_len == 0 && !out->has_gateway) {
		out->gateway = route;
		out->has_gateway = true;
	} else if (!via_gateway && rtm.rtm_scope == RT_SCOPE_LINK && route.dst_len < 32) {
		if (out->subnets_len == MAX_SUBNETS) {
			trace("Too many attached subnets\n");
			return -1;
		}
		out->subnets[out->subnets_len++] = route;
	}
	return 0;
}

struct reader {
	int sock;
	size_t len;
	size_t off;
	uint8_t buf[8192];
};

static int next_message(struct reader *reader, struct nlmsghdr *header, const uint8_t **payload) {
	if (reader->off >= reader->len) {
		ssize_t received = recv(reader->sock, reader->buf, sizeof reader->buf, 0);
		if (received <= 0) {
			trace("Could not recv from netlink: %s\n", strerror(errno));
			return -1;
		}
		reader->len = (size_t)received;
		reader->off = 0;
	}
	size_t left = reader->len - reader->off;
	if (left < sizeof *header) {
		return -1;
	}
	memcpy(header, reader->buf + reader->off, sizeof *header);
	if (header->nlmsg_len < sizeof *header || header->nlmsg_len > left) {
		return -1;
	}
	*payload = reader->buf + reader->off + sizeof *header;
	reader->off += aligned(header->nlmsg_len);
	return 0;
}

static int read_ack(struct reader *reader) {
	struct nlmsghdr header;
	const uint8_t *payload = NULL;
	struct nlmsgerr reply;
	if (next_message(reader, &header, &payload) || header.nlmsg_type != NLMSG_ERROR ||
	    header.nlmsg_len < sizeof header + sizeof reply) {
		return -1;
	}
	memcpy(&reply, payload, sizeof reply);
	if (reply.error) {
		trace("netlink request failed: %s\n", strerror(-reply.error));
		return -1;
	}
	return 0;
}

static int dump_routes(struct reader *reader, struct routes *out) {
	struct {
		struct nlmsghdr header;
		struct rtmsg route;
	} request = {
	    .header = {.nlmsg_len = sizeof request,
	               .nlmsg_type = RTM_GETROUTE,
	               .nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP},
	    .route = {.rtm_family = AF_INET},
	};
	if (send(reader->sock, &request, sizeof request, 0) != (ssize_t)sizeof request) {
		trace("Could not send route dump request: %s\n", strerror(errno));
		return -1;
	}
	while (true) {
		struct nlmsghdr header;
		const uint8_t *payload = NULL;
		if (next_message(reader, &header, &payload) || header.nlmsg_type == NLMSG_ERROR) {
			return -1;
		}
		if (header.nlmsg_type == NLMSG_DONE) {
			return 0;
		}
		if (header.nlmsg_type == RTM_NEWROUTE &&
		    parse_route(payload, header.nlmsg_len - sizeof header, out)) {
			return -1;
		}
	}
}

// Without a gateway the destination is attached to the device.
static int replace_route(struct reader *reader, const struct route *route) {
	bool via_gateway = route->gateway != 0;
	struct route_request request = {
	    .header = {.nlmsg_len =
	                   (uint32_t)(via_gateway ? sizeof request
	                                          : offsetof(struct route_request, gateway_attr)),
	               .nlmsg_type = RTM_NEWROUTE,
	               .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE | NLM_F_REPLACE},
	    .route = {.rtm_family = AF_INET,
	              .rtm_dst_len = route->dst_len,
	              .rtm_table = RT_TABLE_MAIN,
	              .rtm_protocol = RTPROT_BOOT,
	              .rtm_scope = (uint8_t)(via_gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK),
	              .rtm_type = RTN_UNICAST},
	    .dst_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_DST},
	    .dst = route->dst,
	    .oif_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_OIF},
	    .oif = route->oif,
	    .gateway_attr = {.rta_len = sizeof(struct rtattr) + 4, .rta_type = RTA_GATEWAY},
	    .gateway = route->gateway,
	};
	ssize_t len = (ssize_t)request.header.nlmsg_len;
	if (send(reader->sock, &request, (size_t)len, 0) != len) {
		trace("Could not send route request: %s\n", strerror(errno));
		return -1;
	}
	return read_ack(reader);
}

int route_subnet_via_gateway(void) {
	struct reader reader = {.sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE)};
	if (reader.sock < 0) {
		trace("Could not open netlink socket: %s\n", strerror(errno));
		return -1;
	}

	struct routes routes = {0};
	int err = dump_routes(&reader, &routes);
	for (ptrdiff_t i = 0; !err && routes.has_gateway && i < routes.subnets_len; i++) {
		const struct route *subnet = &routes.subnets[i];
		uint32_t gateway = routes.gateway.gateway;
		if (subnet->oif != routes.gateway.oif || !in_subnet(gateway, subnet)) {
			continue;
		}
		// The gateway stays attached: the routes through it need that.
		struct route to_gateway = {.dst = gateway, .dst_len = 32, .oif = subnet->oif};
		struct route via_gateway = *subnet;
		via_gateway.gateway = gateway;
		err = replace_route(&reader, &to_gateway);
		if (!err) {
			err = replace_route(&reader, &via_gateway);
		}
	}

	close(reader.sock);
	return err;
}
