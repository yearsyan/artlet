// SPDX-License-Identifier: Apache-2.0
// Real ICU data and C/C++ implementation smoke, not Java/ART execution.
#include <cstdio>
#include <cstring>
#include <unicode/ucal.h>
#include <unicode/uclean.h>
#include <unicode/icudataver.h>
#include <unicode/ustring.h>
int main() {
  UErrorCode status = U_ZERO_ERROR;
  u_init(&status);
  if (U_FAILURE(status)) { std::fprintf(stderr, "u_init: %s\n", u_errorName(status)); return 1; }
  UVersionInfo version;
  u_getDataVersion(version, &status);
  if (U_FAILURE(status)) return 2;
  const UChar input[] = { 's', 't', 'r', 'a', 0xdf, 'e' };
  const UChar expected[] = { 'S', 'T', 'R', 'A', 'S', 'S', 'E' };
  UChar output[16];
  int length = u_strToUpper(output, 16, input, 6, "de_DE", &status);
  if (U_FAILURE(status) || length != 7 || std::memcmp(output, expected, sizeof(expected))) return 3;
  const char* tz = ucal_getTZDataVersion(&status);
  if (U_FAILURE(status) || tz == nullptr || std::strlen(tz) < 5) return 4;
  char version_string[U_MAX_VERSION_STRING_LENGTH];
  u_versionToString(version, version_string);
  std::printf("ICU_DATA_PASS version=%s timezone=%s execution_test=false\n", version_string, tz);
  u_cleanup();
  return 0;
}
