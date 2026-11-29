// SKIFsvc.cpp : Defines the entry point for the application.
//
// Size and dependencies are kept to a minimum:
//   - The CRT startup code is skipped by using a custom entry point (SKIFsvcMain).
//   - The CRT is still linked statically as it provides the support code
//       for stack cookies (/GS) and Control Flow Guard (/guard:cf).
//   - Do not use anything that requires the CRT to be initialized, such as
//       static constructors, the heap functions, or C++ exceptions.

#include <Windows.h>
#include <strsafe.h>

#ifdef _WIN64
#define SK_BITNESS L"64"
#else
#define SK_BITNESS L"32"
#endif

static constexpr wchar_t SK_DLL_NAME []       = L"SpecialK" SK_BITNESS L".dll";
static constexpr wchar_t SK_TEARDOWN_EVENT [] = L"Local\\SK_GlobalHookTeardown" SK_BITNESS;

// Initializes the stack cookie; this is normally done by the CRT startup code
extern "C" void __cdecl __security_init_cookie (void);

static bool
FileExists (LPCWSTR wszPath)
{
  DWORD    dwAttrib  = GetFileAttributesW (wszPath);

  return  (dwAttrib != INVALID_FILE_ATTRIBUTES &&
         !(dwAttrib  & FILE_ATTRIBUTE_DIRECTORY));
}

static bool
ContainsI (LPCWSTR wszString, LPCWSTR wszSubstring)
{
  return FindStringOrdinal (FIND_FROMSTART, wszString, -1, wszSubstring, -1, TRUE) >= 0;
}

template <size_t N>
static bool
CombineStrings (wchar_t (&wszOut) [N], LPCWSTR wszFirst, LPCWSTR wszSecond)
{
  return SUCCEEDED (StringCchCopyW (wszOut, N, wszFirst )) &&
         SUCCEEDED (StringCchCatW  (wszOut, N, wszSecond));
}

// Skips past the executable name, which might be quoted
static LPWSTR
GetArguments (void)
{
  LPWSTR wszCmdLine = GetCommandLineW ( );
  bool   bQuoted    = false;

  while (*wszCmdLine > L' ' || (*wszCmdLine != L'\0' && bQuoted))
  {
    if (*wszCmdLine == L'"')
      bQuoted = ! bQuoted;

    wszCmdLine++;
  }

  while (*wszCmdLine != L'\0' && *wszCmdLine <= L' ')
    wszCmdLine++;

  return wszCmdLine;
}

static void
ShowErrorMessage (DWORD lastError)
{
  wchar_t wszReason  [512];
  wchar_t wszMessage [768];

  // FORMAT_MESSAGE_MAX_WIDTH_MASK removes the line breaks
  if (FormatMessageW (FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK,
                      nullptr, lastError, 0, wszReason, ARRAYSIZE (wszReason), nullptr) == 0)
    wszReason [0] = L'\0';

  DWORD_PTR args [] = { (DWORD_PTR)SK_DLL_NAME, lastError, (DWORD_PTR)wszReason };

  if (FormatMessageW (FORMAT_MESSAGE_FROM_STRING | FORMAT_MESSAGE_ARGUMENT_ARRAY,
                      L"There was a problem starting %1\n\n[%2!lu!] %3", 0, 0,
                      wszMessage, ARRAYSIZE (wszMessage), (va_list *)args) != 0)
    MessageBoxW (nullptr, wszMessage, L"SKIFsvc", MB_OK | MB_ICONERROR);
}

using DLL_t = void (WINAPI *)(HWND hwnd, HINSTANCE hInst, LPCSTR lpszCmdLine, int nCmdShow);

// Not inlined, as the stack cookie must be initialized before this function is entered
static __declspec (noinline) DWORD
RunService (void)
{
  LPWSTR wszArguments = GetArguments ( );

  const bool bStop    = ContainsI (wszArguments, L"Stop");
  const bool bStart   = ContainsI (wszArguments, L"Start");
#ifndef _WIN64
  const bool bProxy64 = ContainsI (wszArguments, L"Proxy64");
#endif

  // Autostarting SKIFsvc through the registry autorun method
  //   defaults the working directory to C:\WINDOWS\system32.
  wchar_t wszCurrentPath [MAX_PATH + 2];
  DWORD   dwLength = GetCurrentDirectoryW (MAX_PATH, wszCurrentPath);

  if (dwLength == 0 || dwLength >= MAX_PATH)
    wszCurrentPath [0] = L'\0';

  // Executable path (retains the trailing backslash)
  wchar_t wszExeFolder [MAX_PATH + 2];
  dwLength = GetModuleFileNameW (nullptr, wszExeFolder, MAX_PATH);

  if (dwLength >= MAX_PATH)
    dwLength = 0;

  while (dwLength > 0 && wszExeFolder [dwLength - 1] != L'\\')
    dwLength--;

  wszExeFolder [dwLength] = L'\0';

  // We only change if \Windows\sys is discovered to allow users
  //   weird setups where the service hosts are located elsewhere.
  if (ContainsI (wszCurrentPath, L"\\Windows\\sys"))
    SetCurrentDirectoryW (wszExeFolder);

  // Now we have to try and locate the DLL file...
  //   The working directory takes priority to allow users to adjust
  //     the location of the DLL files through e.g. a shortcut.
  const LPCWSTR wszTestPaths [][2] = {
    { L"",          L""      },
    { L"",          L"..\\"  },
    { wszExeFolder, L""      },
    { wszExeFolder, L"..\\"  },
  };

  wchar_t wszDllPath [MAX_PATH + 2];
  bool    bDllFound = false;

  for (auto& path : wszTestPaths)
  {
    wchar_t wszFolder   [MAX_PATH + 8];
    wchar_t wszTestPath [MAX_PATH + 32];

    if (! CombineStrings (wszFolder,   path [0],  path [1]   ) ||
        ! CombineStrings (wszTestPath, wszFolder, SK_DLL_NAME))
      continue;

    // LoadLibrary searches the executable folder before the working directory when
    //   given a relative path, so use the full path to load the exact file we found.
    dwLength = GetFullPathNameW (wszTestPath, MAX_PATH, wszDllPath, nullptr);

    if (dwLength > 0 && dwLength < MAX_PATH && FileExists (wszDllPath))
    {
      bDllFound = true;
      break;
    }
  }

  // At this point we should have an idea of where the DLL file is located

#ifndef _WIN64
  // For newer versions we allow proxying the call to our 64-bit sibling
  if (bProxy64 && wszExeFolder [0] != L'\0')
  {
    // Assume SKIFsvc64 is stored in the same folder as SKIFsvc32
    wchar_t wszSVC64   [MAX_PATH + 32];
    wchar_t wszCmdLine [1024];

    if (CombineStrings (wszSVC64,   wszExeFolder,           L"SKIFsvc64.exe") &&
        CombineStrings (wszCmdLine, L"\"SKIFsvc64.exe\" ",  wszArguments))
    {
      STARTUPINFOW        si;
      PROCESS_INFORMATION pi;

      // Initializing using = { } might require memset, which fails to link
      SecureZeroMemory (&si, sizeof (si));

      si.cb          = sizeof (si);
      si.dwFlags     = STARTF_USESHOWWINDOW;
      si.wShowWindow = SW_HIDE;

      // SKIFsvc64 inherits our own working directory
      if (CreateProcessW (wszSVC64, wszCmdLine, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
      {
        CloseHandle (pi.hThread);
        CloseHandle (pi.hProcess);
      }
    }

    Sleep (50);
  }
#endif

  DWORD   lastError = NO_ERROR;
  HMODULE SKModule  = nullptr;

  if (! bDllFound)
    lastError = ERROR_FILE_NOT_FOUND;

  else if ((SKModule = LoadLibraryW (wszDllPath)) == nullptr)
    lastError = GetLastError ( );

  if (SKModule != nullptr)
  {
    LPCSTR szCommand = "Install";

    if (bStop)
      szCommand = "Remove";

    else if (! bStart)
    {
      HANDLE hService = OpenEventW (SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, SK_TEARDOWN_EVENT);

      if (hService != nullptr)
      {
        // An already signaled event means the service was told to stop, so do not
        //   mistake a lingering event (kept open by another process) for a running service.
        if (WaitForSingleObject (hService, 0) != WAIT_OBJECT_0)
        {
          SetEvent (hService);
          szCommand = nullptr;
        }

        CloseHandle (hService);
      }
    }

    if (szCommand != nullptr)
    {
      auto RunDLL_InjectionManager = (DLL_t)GetProcAddress (SKModule, "RunDLL_InjectionManager");

      if (RunDLL_InjectionManager != nullptr)
        RunDLL_InjectionManager (nullptr, nullptr, szCommand, SW_HIDE);
      else
        lastError = GetLastError ( );
    }

    Sleep (50);

    FreeLibrary (SKModule);
  }

  if (lastError != NO_ERROR)
    ShowErrorMessage (lastError);

  return lastError;
}

// Must not use stack cookies itself, as it is what initializes them
extern "C" __declspec (safebuffers) DWORD WINAPI
SKIFsvcMain (void)
{
  __security_init_cookie ( );

  // Returning from the entry point would not terminate any remaining threads
  ExitProcess (RunService ( ));
}
