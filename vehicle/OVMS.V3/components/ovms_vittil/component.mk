#
# Vittil crash reports: the glue between OVMS and the Vittil SDK
# (components/vittil). Built only with CONFIG_OVMS_COMP_VITTIL.
#

ifdef CONFIG_OVMS_COMP_VITTIL
COMPONENT_ADD_INCLUDEDIRS:=src
COMPONENT_SRCDIRS:=src
COMPONENT_EMBED_TXTFILES := trustedca/gts_root_r4.pem
COMPONENT_ADD_LDFLAGS = -Wl,--whole-archive -l$(COMPONENT_NAME) -Wl,--no-whole-archive
endif
