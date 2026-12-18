#pragma once

#include "ns_amd64.h"

ns_return_bool ns_pe_emit(ns_ssa_module *ssa, ns_str output_path);
void ns_pe_link(const char **inputs, const char *path);
