/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * What the service manager remembers about services and does with it: actions after a failure, dependents, security,
 * privileges, and that `net` waits for them
 *
 *   services64.exe
 *
 * The program is the service, too: `services64.exe service <file>` writes a line to the file each time it starts.
 * With `slow` as another argument it takes its time to start and to stop, with `broken` it doesn't start.
 */

#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <winsvc.h>
#include <sddl.h>

#include "wintest.h"

#define NAME L"LswTestService"

static SERVICE_STATUS_HANDLE handle;
static SERVICE_STATUS status = { SERVICE_WIN32_OWN_PROCESS };
static HANDLE stop_event;
static WCHAR log_path[MAX_PATH], kind[16];

static void set_state( DWORD state, DWORD error )
{
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP : 0;
    status.dwWin32ExitCode = error;
    SetServiceStatus( handle, &status );
}

static DWORD WINAPI control( DWORD code, DWORD type, void *data, void *context )
{
    switch (code)
    {
    case SERVICE_CONTROL_STOP:
        SetEvent( stop_event );
        return NO_ERROR;
    case 200:  /* crash */
        TerminateProcess( GetCurrentProcess(), 7 );
        break;
    case 201:  /* give up in an orderly way */
        set_state( SERVICE_STOPPED, ERROR_GEN_FAILURE );
        return NO_ERROR;
    }
    return NO_ERROR;
}

static void add_line( const char *text )
{
    HANDLE file = CreateFileW( log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL );
    DWORD size;

    WriteFile( file, text, strlen( text ), &size, NULL );
    CloseHandle( file );
}

static void take_time( DWORD state )
{
    int i;

    status.dwWaitHint = 1000;
    for (i = 0; i < 5; i++)
    {
        status.dwCheckPoint++;
        set_state( state, 0 );
        Sleep( 400 );
    }
    status.dwCheckPoint = status.dwWaitHint = 0;
}

static void WINAPI service_main( DWORD argc, WCHAR **argv )
{
    handle = RegisterServiceCtrlHandlerExW( NAME, control, NULL );
    stop_event = CreateEventW( NULL, TRUE, FALSE, NULL );
    add_line( "s" );
    if (!wcscmp( kind, L"broken" ))
    {
        status.dwServiceSpecificExitCode = 4711;
        set_state( SERVICE_STOPPED, ERROR_SERVICE_SPECIFIC_ERROR );
        return;
    }
    if (!wcscmp( kind, L"slow" )) take_time( SERVICE_START_PENDING );
    set_state( SERVICE_RUNNING, 0 );
    WaitForSingleObject( stop_event, INFINITE );
    if (!wcscmp( kind, L"slow" )) take_time( SERVICE_STOP_PENDING );
    set_state( SERVICE_STOPPED, 0 );
}

static SC_HANDLE manager, service;

/* the letters that the service and the command have written */
static const char *read_log( void )
{
    static char text[100];
    HANDLE file = CreateFileW( log_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL );
    DWORD size = 0;

    ReadFile( file, text, sizeof(text) - 1, &size, NULL );
    text[size] = 0;
    CloseHandle( file );
    return text;
}

static BOOL wait_log( const char *expect, DWORD timeout )
{
    ULONGLONG end = GetTickCount64() + timeout;

    while (strcmp( read_log(), expect ))
    {
        if (GetTickCount64() > end) return FALSE;
        Sleep( 50 );
    }
    return TRUE;
}

static DWORD wait_state( SC_HANDLE handle, DWORD state, DWORD timeout )
{
    ULONGLONG end = GetTickCount64() + timeout;
    SERVICE_STATUS status;

    for (;;)
    {
        if (!QueryServiceStatus( handle, &status )) return 0;
        if (status.dwCurrentState == state || GetTickCount64() > end) return status.dwCurrentState;
        Sleep( 50 );
    }
}

static void test_settings( void )
{
    static WCHAR message[] = L"Restarting", command[] = L"cmd /c rem", empty[] = L"", privileges[] = L"SeBackupPrivilege\0SeTcbPrivilege\0";
    BYTE buffer[1024], bufferA[1024];
    SERVICE_FAILURE_ACTIONSW actions = { 0 }, *info = (SERVICE_FAILURE_ACTIONSW *)buffer;
    SERVICE_FAILURE_ACTIONSA *infoA = (SERVICE_FAILURE_ACTIONSA *)bufferA;
    SERVICE_FAILURE_ACTIONS_FLAG flag = { TRUE }, *flag_info = (SERVICE_FAILURE_ACTIONS_FLAG *)buffer;
    SERVICE_REQUIRED_PRIVILEGES_INFOW priv = { privileges }, *priv_info = (SERVICE_REQUIRED_PRIVILEGES_INFOW *)buffer;
    SERVICE_REQUIRED_PRIVILEGES_INFOA *priv_infoA = (SERVICE_REQUIRED_PRIVILEGES_INFOA *)bufferA;
    SERVICE_SID_INFO sid = { SERVICE_SID_TYPE_UNRESTRICTED }, *sid_info = (SERVICE_SID_INFO *)buffer;
    SC_ACTION list[] = { { SC_ACTION_RESTART, 100 }, { SC_ACTION_RUN_COMMAND, 200 }, { SC_ACTION_NONE, 300 } };
    DWORD size, needed;
    SC_HANDLE other;
    BOOL ret;

    /* nothing is set */
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, NULL, 0, &needed );
    CHECK( !ret && GetLastError() == ERROR_INSUFFICIENT_BUFFER, "error %lu", GetLastError() );
    memset( buffer, 0xcc, sizeof(buffer) );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, buffer, sizeof(buffer), &size );
    CHECK( ret && size == needed && !info->cActions && !info->dwResetPeriod && !info->lpCommand && !info->lpRebootMsg,
           "%d %lu %lu %lu", ret, size, needed, info->cActions );

    actions.dwResetPeriod = 1234;
    actions.lpRebootMsg = message;
    actions.lpCommand = command;
    actions.cActions = 3;
    actions.lpsaActions = list;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, NULL, 0, &needed );
    CHECK( !ret && GetLastError() == ERROR_INSUFFICIENT_BUFFER && needed > sizeof(*info), "%lu, error %lu", needed, GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, buffer, needed, &size );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( info->dwResetPeriod == 1234 && info->cActions == 3 && !memcmp( info->lpsaActions, list, sizeof(list) ), "%lu %lu",
           info->dwResetPeriod, info->cActions );
    CHECK( info->lpRebootMsg && !wcscmp( info->lpRebootMsg, message ), "%ls", info->lpRebootMsg );
    CHECK( info->lpCommand && !wcscmp( info->lpCommand, command ), "%ls", info->lpCommand );
    ret = QueryServiceConfig2A( service, SERVICE_CONFIG_FAILURE_ACTIONS, bufferA, sizeof(bufferA), &size );
    CHECK( ret && infoA->cActions == 3 && !memcmp( infoA->lpsaActions, list, sizeof(list) ) && !strcmp( infoA->lpCommand, "cmd /c rem" )
           && !strcmp( infoA->lpRebootMsg, "Restarting" ), "%d error %lu", ret, GetLastError() );

    /* parts of it */
    memset( &actions, 0, sizeof(actions) );
    actions.lpRebootMsg = empty;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, buffer, sizeof(buffer), &size );
    CHECK( ret && info->cActions == 3 && info->dwResetPeriod == 1234 && !info->lpRebootMsg && info->lpCommand
           && !wcscmp( info->lpCommand, command ), "%d %lu", ret, info->cActions );
    actions.lpCommand = empty;
    actions.lpsaActions = list;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, buffer, sizeof(buffer), &size );
    CHECK( ret && !info->cActions && !info->dwResetPeriod && !info->lpCommand, "%d %lu", ret, info->cActions );

    /* restarting needs the right to do that */
    other = OpenServiceW( manager, NAME, SERVICE_CHANGE_CONFIG );
    actions.cActions = 1;
    SetLastError( 0xdeadbeef );
    ret = ChangeServiceConfig2W( other, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( !ret && GetLastError() == ERROR_ACCESS_DENIED, "%d, error %lu", ret, GetLastError() );
    CloseServiceHandle( other );

    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, buffer, sizeof(buffer), &size );
    CHECK( ret && size == sizeof(flag) && !flag_info->fFailureActionsOnNonCrashFailures, "%d %lu", ret, size );
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2A( service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, buffer, sizeof(buffer), &size );
    CHECK( ret && flag_info->fFailureActionsOnNonCrashFailures == TRUE, "%d", ret );
    flag.fFailureActionsOnNonCrashFailures = FALSE;
    ret = ChangeServiceConfig2A( service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag );
    CHECK( ret, "error %lu", GetLastError() );

    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_SERVICE_SID_INFO, buffer, sizeof(buffer), &size );
    CHECK( ret && sid_info->dwServiceSidType == SERVICE_SID_TYPE_NONE, "%d", ret );
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_SERVICE_SID_INFO, &sid );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_SERVICE_SID_INFO, buffer, sizeof(buffer), &size );
    CHECK( ret && sid_info->dwServiceSidType == SERVICE_SID_TYPE_UNRESTRICTED, "%d", ret );
    sid.dwServiceSidType = 2;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_SERVICE_SID_INFO, &sid );
    CHECK( !ret && GetLastError() == ERROR_INVALID_PARAMETER, "%d, error %lu", ret, GetLastError() );

    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, buffer, sizeof(buffer), &size );
    CHECK( ret && !priv_info->pmszRequiredPrivileges, "%d", ret );
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &priv );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, buffer, sizeof(buffer), &size );
    CHECK( ret && priv_info->pmszRequiredPrivileges && !memcmp( priv_info->pmszRequiredPrivileges, privileges, sizeof(privileges) - sizeof(WCHAR) ),
           "%d, error %lu", ret, GetLastError() );
    ret = QueryServiceConfig2A( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, bufferA, sizeof(bufferA), &size );
    CHECK( ret && priv_infoA->pmszRequiredPrivileges && !memcmp( priv_infoA->pmszRequiredPrivileges, "SeBackupPrivilege\0SeTcbPrivilege\0", 34 ),
           "%d, error %lu", ret, GetLastError() );
    priv.pmszRequiredPrivileges = empty;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, &priv );
    CHECK( ret, "error %lu", GetLastError() );
    ret = QueryServiceConfig2W( service, SERVICE_CONFIG_REQUIRED_PRIVILEGES_INFO, buffer, sizeof(buffer), &size );
    CHECK( ret && !priv_info->pmszRequiredPrivileges, "%d", ret );
}

static void test_security( void )
{
    BYTE buffer[1024];
    SECURITY_INFORMATION info = OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION;
    PSECURITY_DESCRIPTOR sd;
    DWORD size, needed;
    SC_HANDLE other;
    WCHAR *str;
    BOOL ret;

    ret = QueryServiceObjectSecurity( service, info, NULL, 0, &needed );
    CHECK( !ret && GetLastError() == ERROR_INSUFFICIENT_BUFFER, "error %lu", GetLastError() );
    ret = QueryServiceObjectSecurity( service, info, buffer, needed, &size );
    CHECK( ret && size == needed, "%lu %lu, error %lu", size, needed, GetLastError() );
    ret = ConvertSecurityDescriptorToStringSecurityDescriptorW( buffer, SDDL_REVISION_1, info, &str, NULL );
    CHECK( ret && wcsstr( str, L"O:SY" ) && wcsstr( str, L"(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)" ), "%ls", str );
    LocalFree( str );

    ConvertStringSecurityDescriptorToSecurityDescriptorW( L"D:(A;;GA;;;WD)", SDDL_REVISION_1, &sd, NULL );
    ret = SetServiceObjectSecurity( service, DACL_SECURITY_INFORMATION, sd );
    CHECK( ret, "error %lu", GetLastError() );
    LocalFree( sd );
    ret = QueryServiceObjectSecurity( service, info, buffer, sizeof(buffer), &size );
    CHECK( ret, "error %lu", GetLastError() );
    ConvertSecurityDescriptorToStringSecurityDescriptorW( buffer, SDDL_REVISION_1, info, &str, NULL );
    CHECK( !wcscmp( str, L"O:SYD:(A;;GA;;;WD)" ), "%ls", str );
    LocalFree( str );

    other = OpenServiceW( manager, NAME, SERVICE_QUERY_STATUS );
    ret = QueryServiceObjectSecurity( other, DACL_SECURITY_INFORMATION, buffer, sizeof(buffer), &size );
    CHECK( !ret && GetLastError() == ERROR_ACCESS_DENIED, "%d, error %lu", ret, GetLastError() );
    CloseServiceHandle( other );

    ret = QueryServiceObjectSecurity( manager, DACL_SECURITY_INFORMATION, buffer, sizeof(buffer), &size );
    CHECK( ret, "error %lu", GetLastError() );
}

static SC_HANDLE create_dependent( const WCHAR *name, const WCHAR *path, const WCHAR *depend )
{
    SC_HANDLE ret = CreateServiceW( manager, name, NULL, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START,
                                    SERVICE_ERROR_IGNORE, path, NULL, NULL, depend, NULL, NULL );
    CHECK( ret != NULL, "error %lu", GetLastError() );
    return ret;
}

static void test_dependents( const WCHAR *path )
{
    ENUM_SERVICE_STATUSW list[16];
    ENUM_SERVICE_STATUSA listA[16];
    SERVICE_STATUS state;
    SC_HANDLE first, second;
    DWORD size, needed, count;
    BOOL ret;

    ret = EnumDependentServicesW( service, SERVICE_STATE_ALL, NULL, 0, &size, &count );
    CHECK( ret && !count, "%d %lu, error %lu", ret, count, GetLastError() );

    /* the second one needs the first one, which needs the service */
    first = create_dependent( L"LswTestFirst", path, NAME L"\0" );
    second = create_dependent( L"LswTestSecond", path, L"LswTestFirst\0" );

    ret = EnumDependentServicesW( service, SERVICE_STATE_ALL, NULL, 0, &needed, &count );
    CHECK( !ret && GetLastError() == ERROR_MORE_DATA && needed > 2 * sizeof(*list), "%d %lu, error %lu", ret, needed, GetLastError() );
    ret = EnumDependentServicesW( service, SERVICE_STATE_ALL, list, needed, &size, &count );
    CHECK( ret && count == 2, "%d %lu, error %lu", ret, count, GetLastError() );
    if (count == 2)
    {
        CHECK( !wcscmp( list[0].lpServiceName, L"LswTestSecond" ), "%ls", list[0].lpServiceName );
        CHECK( !wcscmp( list[1].lpServiceName, L"LswTestFirst" ), "%ls", list[1].lpServiceName );
        CHECK( list[0].ServiceStatus.dwCurrentState == SERVICE_STOPPED, "%lu", list[0].ServiceStatus.dwCurrentState );
    }
    ret = EnumDependentServicesA( service, SERVICE_STATE_ALL, listA, sizeof(listA), &size, &count );
    CHECK( ret && count == 2 && !strcmp( listA[1].lpServiceName, "LswTestFirst" ), "%d %lu", ret, count );
    ret = EnumDependentServicesW( service, SERVICE_ACTIVE, list, sizeof(list), &size, &count );
    CHECK( ret && !count, "%d %lu", ret, count );
    ret = EnumDependentServicesW( service, 0, list, sizeof(list), &size, &count );
    CHECK( !ret && GetLastError() == ERROR_INVALID_PARAMETER, "%d, error %lu", ret, GetLastError() );

    /* the first one starts the service, which can't stop before it */
    ret = StartServiceW( first, 0, NULL );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_state( first, SERVICE_RUNNING, 20000 ) == SERVICE_RUNNING, "not running" );
    CHECK( wait_state( service, SERVICE_RUNNING, 1000 ) == SERVICE_RUNNING, "not running" );
    ret = EnumDependentServicesW( service, SERVICE_ACTIVE, list, sizeof(list), &size, &count );
    CHECK( ret && count == 1, "%d %lu", ret, count );
    ret = ControlService( service, SERVICE_CONTROL_STOP, &state );
    CHECK( !ret && GetLastError() == ERROR_DEPENDENT_SERVICES_RUNNING, "%d, error %lu", ret, GetLastError() );
    ret = ControlService( first, SERVICE_CONTROL_STOP, &state );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_state( first, SERVICE_STOPPED, 20000 ) == SERVICE_STOPPED, "not stopped" );
    ret = ControlService( service, SERVICE_CONTROL_STOP, &state );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_state( service, SERVICE_STOPPED, 20000 ) == SERVICE_STOPPED, "not stopped" );

    CHECK( DeleteService( second ), "error %lu", GetLastError() );
    CHECK( DeleteService( first ), "error %lu", GetLastError() );
    CloseServiceHandle( second );
    CloseServiceHandle( first );
}

/* the exit code of `net` with these arguments, and what it says */
static DWORD run_net( const WCHAR *args, char *output, DWORD size )
{
    SECURITY_ATTRIBUTES attr = { sizeof(attr), NULL, TRUE };
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi;
    DWORD code = ~0u, len, pos = 0;
    WCHAR command[200];
    HANDLE read;

    swprintf( command, ARRAYSIZE(command), L"net %ls", args );
    CreatePipe( &read, &si.hStdOutput, &attr, 0 );
    SetHandleInformation( read, HANDLE_FLAG_INHERIT, 0 );
    si.dwFlags = STARTF_USESTDHANDLES;
    if (CreateProcessW( NULL, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi ))
    {
        CloseHandle( si.hStdOutput );
        while (pos < size - 1 && ReadFile( read, output + pos, size - 1 - pos, &len, NULL ) && len) pos += len;
        WaitForSingleObject( pi.hProcess, 60000 );
        GetExitCodeProcess( pi.hProcess, &code );
        CloseHandle( pi.hProcess );
        CloseHandle( pi.hThread );
    }
    else CloseHandle( si.hStdOutput );
    output[pos] = 0;
    CloseHandle( read );
    return code;
}

static void test_net( const WCHAR *path )
{
    WCHAR command[2 * MAX_PATH + 50];
    SC_HANDLE slow, broken;
    char text[1000];
    ULONGLONG time;
    DWORD code;
    int i;

    swprintf( command, ARRAYSIZE(command), L"%ls slow", path );
    slow = CreateServiceW( manager, L"LswTestSlow", L"LSW's slow service", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                           SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE, command, NULL, NULL, NULL, NULL, NULL );
    CHECK( slow != NULL, "error %lu", GetLastError() );
    swprintf( command, ARRAYSIZE(command), L"%ls broken", path );
    broken = create_dependent( L"LswTestBroken", command, NULL );

    /* it returns when the service has started or stopped, so that this can be repeated */
    for (i = 0; i < 2; i++)
    {
        time = GetTickCount64();
        code = run_net( i ? L"start \"LSW's slow service\"" : L"start LswTestSlow", text, sizeof(text) );
        time = GetTickCount64() - time;
        CHECK( !code && strstr( text, "LSW's slow service" ), "%lu, %s", code, text );
        CHECK( wait_state( slow, SERVICE_RUNNING, 0 ) == SERVICE_RUNNING && time >= 1500, "after %llu ms", time );
        code = run_net( L"start LswTestSlow", text, sizeof(text) );
        CHECK( code == 2, "%lu, %s", code, text );

        time = GetTickCount64();
        code = run_net( L"stop LswTestSlow", text, sizeof(text) );
        time = GetTickCount64() - time;
        CHECK( !code, "%lu, %s", code, text );
        CHECK( wait_state( slow, SERVICE_STOPPED, 0 ) == SERVICE_STOPPED && time >= 1500, "after %llu ms", time );
    }
    code = run_net( L"stop LswTestSlow", text, sizeof(text) );
    CHECK( code == 2, "%lu, %s", code, text );

    code = run_net( L"start LswTestBroken", text, sizeof(text) );
    CHECK( code == 2 && strstr( text, "4711" ), "%lu, %s", code, text );
    code = run_net( L"start LswTestMissing", text, sizeof(text) );
    CHECK( code == 2, "%lu, %s", code, text );

    CHECK( DeleteService( slow ), "error %lu", GetLastError() );
    CHECK( DeleteService( broken ), "error %lu", GetLastError() );
    CloseServiceHandle( slow );
    CloseServiceHandle( broken );
}

static void test_failure( void )
{
    WCHAR command[MAX_PATH + 100];
    SC_ACTION list[] = { { SC_ACTION_RESTART, 100 }, { SC_ACTION_RUN_COMMAND, 100 }, { SC_ACTION_NONE, 0 } };
    SERVICE_FAILURE_ACTIONSW actions = { 3600, NULL, command, 3, list };
    SERVICE_FAILURE_ACTIONS_FLAG flag = { TRUE };
    SERVICE_STATUS state;
    BOOL ret;

    /* the command gets the number of failures */
    swprintf( command, ARRAYSIZE(command), L"cmd /c <nul (set /p x=%%1%%)>>\"%ls\"", log_path );
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( ret, "error %lu", GetLastError() );
    DeleteFileW( log_path );

    ret = StartServiceW( service, 0, NULL );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_log( "s", 20000 ), "log '%s'", read_log() );

    /* it comes back after the first failure */
    wait_state( service, SERVICE_RUNNING, 20000 );
    ControlService( service, 200, &state );
    CHECK( wait_log( "ss", 30000 ), "log '%s'", read_log() );
    CHECK( wait_state( service, SERVICE_RUNNING, 20000 ) == SERVICE_RUNNING, "not running" );

    /* after the second one there is a command */
    ControlService( service, 200, &state );
    CHECK( wait_log( "ss2", 30000 ), "log '%s'", read_log() );
    CHECK( wait_state( service, SERVICE_STOPPED, 1000 ) == SERVICE_STOPPED, "not stopped" );
    QueryServiceStatus( service, &state );
    CHECK( state.dwWin32ExitCode == ERROR_PROCESS_ABORTED, "error %lu", state.dwWin32ExitCode );

    /* and nothing any more */
    ret = StartServiceW( service, 0, NULL );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_log( "ss2s", 20000 ), "log '%s'", read_log() );
    wait_state( service, SERVICE_RUNNING, 20000 );
    ControlService( service, 200, &state );
    CHECK( wait_state( service, SERVICE_STOPPED, 20000 ) == SERVICE_STOPPED, "not stopped" );
    Sleep( 3000 );
    CHECK( !strcmp( read_log(), "ss2s" ), "log '%s'", read_log() );

    /* a service that stops with an error hasn't failed, unless somebody says that */
    actions.cActions = 1;
    actions.dwResetPeriod = 0;
    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS, &actions );
    CHECK( ret, "error %lu", GetLastError() );
    ret = StartServiceW( service, 0, NULL );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_log( "ss2ss", 20000 ), "log '%s'", read_log() );
    wait_state( service, SERVICE_RUNNING, 20000 );
    ControlService( service, 201, &state );
    CHECK( wait_state( service, SERVICE_STOPPED, 20000 ) == SERVICE_STOPPED, "not stopped" );
    Sleep( 5000 );
    CHECK( !strcmp( read_log(), "ss2ss" ), "log '%s'", read_log() );

    ret = ChangeServiceConfig2W( service, SERVICE_CONFIG_FAILURE_ACTIONS_FLAG, &flag );
    CHECK( ret, "error %lu", GetLastError() );
    ret = StartServiceW( service, 0, NULL );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_log( "ss2sss", 20000 ), "log '%s'", read_log() );
    wait_state( service, SERVICE_RUNNING, 20000 );
    ControlService( service, 201, &state );
    CHECK( wait_log( "ss2ssss", 30000 ), "log '%s'", read_log() );

    /* who stops it doesn't want it back */
    wait_state( service, SERVICE_RUNNING, 20000 );
    ret = ControlService( service, SERVICE_CONTROL_STOP, &state );
    CHECK( ret, "error %lu", GetLastError() );
    CHECK( wait_state( service, SERVICE_STOPPED, 20000 ) == SERVICE_STOPPED, "not stopped" );
    Sleep( 3000 );
    CHECK( !strcmp( read_log(), "ss2ssss" ), "log '%s'", read_log() );
}

int main( void )
{
    WCHAR path[MAX_PATH], command[2 * MAX_PATH + 32], **argv;
    int argc;

    setvbuf( stdout, NULL, _IONBF, 0 );
    argv = CommandLineToArgvW( GetCommandLineW(), &argc );
    if (argc >= 3 && !wcscmp( argv[1], L"service" ))
    {
        WCHAR name[] = L"";
        SERVICE_TABLE_ENTRYW table[] = { { name, service_main }, { NULL, NULL } };

        wcscpy( log_path, argv[2] );
        if (argc > 3) lstrcpynW( kind, argv[3], ARRAYSIZE(kind) );
        return !StartServiceCtrlDispatcherW( table );
    }

    GetTempPathW( MAX_PATH, log_path );
    wcscat( log_path, L"lsw-services.txt" );
    GetModuleFileNameW( NULL, path, MAX_PATH );
    swprintf( command, ARRAYSIZE(command), L"\"%ls\" service \"%ls\"", path, log_path );

    manager = OpenSCManagerW( NULL, NULL, SC_MANAGER_ALL_ACCESS );
    if ((service = OpenServiceW( manager, NAME, SERVICE_ALL_ACCESS )))  /* of an earlier run */
    {
        SERVICE_STATUS state;

        ControlService( service, SERVICE_CONTROL_STOP, &state );
        DeleteService( service );
        CloseServiceHandle( service );
        Sleep( 1000 );
    }
    service = CreateServiceW( manager, NAME, L"LSW's test service", SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                              SERVICE_DEMAND_START, SERVICE_ERROR_IGNORE, command, NULL, NULL, NULL, NULL, NULL );
    CHECK( service != NULL, "error %lu", GetLastError() );
    if (service)
    {
        RUN( test_settings );
        RUN( test_security );
        test_dependents( command );
        test_net( command );
        RUN( test_failure );
        CHECK( DeleteService( service ), "error %lu", GetLastError() );
        CloseServiceHandle( service );
    }
    CloseServiceHandle( manager );
    DeleteFileW( log_path );
    return finish( "services" );
}
