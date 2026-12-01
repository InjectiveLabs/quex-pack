// SPDX-License-Identifier: Apache-2.0
#ifndef ROUTE_H
#define ROUTE_H

// The kernel's ip=dhcp leaves the gateway's subnet directly attached, so the
// guest resolves its peers by ARP. A cloud network answers ARP for the
// gateway only: route_subnet_via_gateway sends that subnet through the gateway.
// Without a default route there is nothing to do.
int route_subnet_via_gateway(void);

#endif
