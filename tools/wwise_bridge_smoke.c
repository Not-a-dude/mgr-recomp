/* Isolated 32-bit Wine test for the three DLL queries and their EXE globals. */
typedef void *handle;
__declspec(dllimport) handle __stdcall GetModuleHandleA(const char *);
__declspec(dllimport) handle __stdcall LoadLibraryA(const char *);
__declspec(dllimport) void * __stdcall GetProcAddress(handle, const char *);
__declspec(dllimport) void * __stdcall VirtualAlloc(void *, unsigned long,
                                                   unsigned long, unsigned long);
__declspec(dllimport) void __stdcall ExitProcess(unsigned int);

void mainCRTStartup(void) {
  unsigned char *image = (unsigned char *)GetModuleHandleA(0);
  unsigned char *region = image + 0x01e50000;
  if (VirtualAlloc(region, 65536, 0x3000, 4) != region) ExitProcess(10);
  image[0x01e5a444] = 1;
  *(unsigned long *)(image + 0x01e5a43c) = 7;
  *(unsigned long *)(image + 0x01e5a438) = 12;

  handle dll = LoadLibraryA("mgr_wwise.dll");
  if (!dll) ExitProcess(11);
#if defined(MGR_LIFTED_SEED)
  unsigned long (*block_size)(unsigned int) =
      (unsigned long (*)(unsigned int))GetProcAddress(dll, "mgr_GetBlockSize");
  if (!block_size) ExitProcess(12);
  unsigned char *pools = image + 0x01e5a800;
  *(unsigned char **)(image + 0x01e5a440) = pools;
  *(unsigned long *)(pools + 4) = 256;
  *(unsigned long *)(pools + 76) = 1024;
  if (block_size(0) != 256 || block_size(1) != 1024) ExitProcess(18);
#else
#ifdef MGR_FULL_MEMORYMGR
  unsigned char (*initialized)(void) = (unsigned char (*)(void))GetProcAddress(dll, "mgr_0136CDC0");
  int (*num_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_0136CE70");
  int (*max_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_0136CE80");
#else
  int (*initialized)(void) = (int (*)(void))GetProcAddress(dll, "mgr_IsInitialized");
  int (*num_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_GetNumPools");
  int (*max_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_GetMaxPools");
#endif
  if (!initialized) ExitProcess(12);
  if (initialized() != 1) ExitProcess(13);
#endif
#if defined(MGR_LIFTED_SEED)
  int (*num_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_GetNumPools");
  int (*max_pools)(void) = (int (*)(void))GetProcAddress(dll, "mgr_GetMaxPools");
#endif
  if (!num_pools || !max_pools) ExitProcess(12);
  if (num_pools() != 7) ExitProcess(14);
  if (max_pools() != 12) ExitProcess(15);
#ifdef MGR_FULL_MEMORYMGR
  unsigned char (*sound_initialized)(void) =
      (unsigned char (*)(void))GetProcAddress(dll, "mgr_013945F0");
  int (*timestamp)(void) = (int (*)(void))GetProcAddress(dll, "mgr_01396030");
  if (!sound_initialized || !timestamp) ExitProcess(16);
  image[0x01e5a550] = 1;
  if (sound_initialized() != 1 || timestamp() != 0) ExitProcess(17);
#endif
  ExitProcess(0);
}
