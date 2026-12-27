
add_executable(win7_apitest win7.c testlist.c win7.rc)
set_module_type(win7_apitest win32cui)
add_importlibs(win7_apitest ws2_32 user32 msvcrt kernel32 ntdll)
add_dependencies(win7_apitest psdk)
add_rostests_file(TARGET win7_apitest)
