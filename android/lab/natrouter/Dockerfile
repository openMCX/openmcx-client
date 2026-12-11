#
# OpenMCS Licence Information : AGPL-3.0-or-later
#

# The NAT router of an Android lab made with --nat-client (lab/androidlab.py): on the lab network and on the NAT
# client's own internal network, it forwards the client's traffic with iptables-nft MASQUERADE (the client's address
# and ports mapped to the router's on the lab network, RFC 4787 endpoint-independent mapping as Linux conntrack does)
# and answers its DNS queries with dnsmasq, forwarding them to Docker's resolver of the lab network.
FROM alpine:latest
RUN apk add --no-cache iptables dnsmasq iproute2
