#pragma once

#include "ns_amd64.h"

ns_return_bool ns_pe_emit(ns_ssa_module *ssa, ns_str output_path, ns_bool windowed);
void ns_pe_link(const char **inputs, const char *path);
void ns_pe_link_ex(const char **inputs, const char *path, const u8 *ico_data, size_t ico_size, ns_bool windowed);
void ns_pe_link_ex_rpath(const char **inputs, const char *path, const u8 *ico_data, size_t ico_size,
                         ns_bool windowed, const char *sdk_rpath);
