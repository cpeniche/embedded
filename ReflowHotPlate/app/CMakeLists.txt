cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mydev_switch)

target_sources(app PRIVATE
  src/main.c
  src/reflow.c
  src/reflow_shell.c
  src/wifi.c
  src/web.c
)

# Web page, gzipped into the firmware as index.html.gz.inc
set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated/)
generate_inc_file_for_target(app
  src/web/index.html
  ${gen_dir}/index.html.gz.inc
  --gzip
)

# Linker section for the HTTP service's resources
zephyr_linker_sources(SECTIONS sections-rom.ld)
zephyr_linker_section(NAME http_resource_desc_reflow_http
  KVMA RAM_REGION GROUP RODATA_REGION
)
