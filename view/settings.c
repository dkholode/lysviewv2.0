/* settings.c - what the page lets one choose. The file is a digit for each, in the order of unit.h; what it lacks stays as it is here. */
#include "unit.h"

volatile int setting[SETTINGS] = { 0, 0, 1, 0, 0, 0 };

static HANDLE file(DWORD how, DWORD make)
{
  static wchar_t path[300];
  wsprintfW(path, L"%ssettings", g_data);
  return CreateFileW(path, how, 0, 0, make, FILE_ATTRIBUTE_NORMAL, 0);
}
static void tell(void) { LOG("[settings] sharp %d, 60 a second %d, two at a time %d, first %d, three at a time %d", setting[SET_SHARP], setting[SET_RATE], setting[SET_CORES], setting[SET_FIRST], setting[SET_THIRD]); }

void settings_load(void)
{
  char c[SETTINGS];
  DWORD n = 0;
  HANDLE h = file(GENERIC_READ, OPEN_EXISTING);
  if (h != INVALID_HANDLE_VALUE) {
    if (!ReadFile(h, c, SETTINGS, &n, 0)) n = 0;
    CloseHandle(h);
  }
  for (DWORD i = 0; i < n; i++) if (c[i] == '0' || c[i] == '1') setting[i] = c[i] - '0';
  tell();
}

void settings_set(int which, int to)
{
  char c[SETTINGS];
  DWORD n = 0;
  if (which < 0 || which >= SETTINGS) return;
  setting[which] = to != 0;
  for (int i = 0; i < SETTINGS; i++) c[i] = (char)('0' + setting[i]);
  HANDLE h = file(GENERIC_WRITE, CREATE_ALWAYS);
  if (h == INVALID_HANDLE_VALUE || !WriteFile(h, c, SETTINGS, &n, 0) || n != SETTINGS) LOGE("[settings] cannot be kept, error %u", GetLastError());
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  tell();
}
