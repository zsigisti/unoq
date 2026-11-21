# profile: WireGuard exit relay for the fracture chain (wg + pf NAT)
include profiles/base/kernel.mk
KOPTIONS	+= wg pf
