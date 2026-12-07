*** Comments ***
The system packages on a running board: top and fetch are packages (the emulator's
image carries them, os/CMakeLists.txt), typed like built-ins, listed as the OS's
own, removable, and a missing one says what it is.
#
#     emu/run-tests.sh emu/tests/sysapps.robot

*** Settings ***
Suite Setup                   Setup
Suite Teardown                Teardown
Test Setup                    Reset Emulation
Resource                      ${RENODEKEYWORDS}

*** Variables ***
${V2}       ${CURDIR}/../..
${ELF}      ${V2}/os/build_pico-emu/rpcortex_v2.elf
${PLAT}     ${CURDIR}/../Renode_RP2040
${PW}       emutest

*** Keywords ***
Boot RPCortex
    Execute Command           $machine_name?="rpcortex"
    Execute Command           $platform_file?=@${PLAT}/boards/raspberry_pico.repl
    Execute Command           include @${PLAT}/boards/initialize_custom_board.resc
    Execute Command           sysbus LoadELF @${ELF}
    Execute Command           sysbus.cpu0 VectorTableOffset 0x00000000
    Execute Command           sysbus.cpu1 VectorTableOffset 0x00000000
    # Load-bearing, not tidiness: see boot.robot.
    Execute Command           logLevel 3 sysbus
    Create Terminal Tester    sysbus.uart0    timeout=60
    Start Emulation

Answer
    [Arguments]               ${prompt}    ${reply}
    Wait For Prompt On Uart   ${prompt}
    Write Line To Uart        ${reply}     waitForEcho=false

Set Up And Log In
    Wait For Line On Uart     First Run Setup
    Answer                    Set a password for 'root'    ${PW}
    Answer                    Confirm password             ${PW}
    Wait For Line On Uart     Root account created
    Answer                    Owner name                   ${EMPTY}
    Answer                    Device name                  ${EMPTY}
    Wait For Line On Uart     No WiFi hardware detected
    Answer                    Timezone offset              ${EMPTY}
    Wait For Line On Uart     All set!
    Answer                    Username                     root
    Answer                    Password                     ${PW}
    Wait For Line On Uart     Welcome, root!

Type
    [Arguments]               ${line}
    Write Line To Uart        ${line} ; echo =done=    waitForEcho=false

Done
    Wait For Line On Uart     ^=done=      treatAsRegex=true

*** Test Cases ***
System Packages Run, Are Listed, And Say When They Are Gone
    [Timeout]                 15 minutes
    Boot RPCortex
    Set Up And Log In

    Type                      pkg list
    Wait For Line On Uart     fetch +[0-9.]+ +[(]system[)]    treatAsRegex=true
    Done

    Type                      top -n 1
    Wait For Line On Uart     Mem +[0-9]+ KB of [0-9]+ KB used    treatAsRegex=true
    Wait For Line On Uart     PID +NAME +STATE    treatAsRegex=true
    Done

    Type                      neofetch
    Wait For Line On Uart     OS +RPCortex v2    treatAsRegex=true
    Done

    Type                      help top
    Wait For Line On Uart     in the system package 'top'
    Done

    Write Line To Uart        sudo pkg remove fetch ; echo =done=    waitForEcho=false
    Answer                    Password    ${PW}
    Wait For Line On Uart     Removed fetch
    Done

    Type                      fetch
    Wait For Line On Uart     'fetch' is part of RPCortex, in the system package 'fetch', which is not installed.
    Wait For Line On Uart     It was removed
    Done

    Type                      update system
    Wait For Line On Uart     fetch +removed    treatAsRegex=true
    Done
