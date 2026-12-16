/* Compile-only stand-in for <pexpert/pexpert.h>. See ../IOKit/IOMemoryDescriptor.h for why these
 * files exist.
 *
 * The only symbol the Wi-Fi sequence uses is PE_parse_boot_argn(), the same boot-argument reader
 * package/Power, package/Sensors and package/UsbDagu use for their `dagu-*` flags. Declaring it here
 * keeps the real signature (name, out-buffer, max length) in front of the compiler: the length is an
 * int in XNU, and DaguWifiPhaseA.cpp passes sizeof(gWifi.mode). */
#ifndef DAGU_WIFI_TEST_STUB_PEXPERT_H
#define DAGU_WIFI_TEST_STUB_PEXPERT_H

extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_len);

#endif /* DAGU_WIFI_TEST_STUB_PEXPERT_H */
