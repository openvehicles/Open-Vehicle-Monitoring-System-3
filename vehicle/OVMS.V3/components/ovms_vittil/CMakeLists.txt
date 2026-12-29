set(srcs)
set(include_dirs)
set(embed_txtfiles)

if (CONFIG_OVMS_COMP_VITTIL)
  list(APPEND srcs "src/ovms_vittil.cpp")
  list(APPEND include_dirs "src")
  list(APPEND embed_txtfiles "trustedca/gts_root_r4.pem")
endif ()

# requirements can't depend on config
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS ${include_dirs}
                       PRIV_REQUIRES "main" "vittil"
                       EMBED_TXTFILES ${embed_txtfiles}
                       WHOLE_ARCHIVE)
