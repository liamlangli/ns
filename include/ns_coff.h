#pragma once
#include "ns_amd64.h"

// Write an AMD64 Windows ABI module as one relocatable COFF object.
ns_bool ns_coff_write(ns_amd64_module_bin *module, ns_str path);
