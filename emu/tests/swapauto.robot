*** Comments ***
Swap.Auto on a board with no tabs: it is on by default and says what it can do,
meminfo and fetch show swap, and `sudo swap auto off` turns it off.
#
#     emu/run-tests.sh emu/tests/swapauto.robot
#
# The emulator image is a Pico's: no `tabs`, so Swap.Auto here is the stand-in
# (shell/swappage_off.cpp), which writes nothing and starts no swap file; what
# this proves is the setting and the status lines on such an image.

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
Swap Auto On A Board Without Tabs
    [Timeout]                 15 minutes
    Boot RPCortex
    Set Up And Log In

    Type                      swap auto
    Wait For Line On Uart     Auto[ ]+on [(]no tabs: 0 app frames, 0 KB, dropped[)]    treatAsRegex=true
    Done

    Type                      meminfo
    Wait For Line On Uart     Swap[ ]+: 0 of 0 KB, 0 KB paged out [(]Swap.Auto on[)]    treatAsRegex=true
    Done

    Type                      fetch
    Wait For Line On Uart     Swap[ ]+0 KB of 0 KB, 0 hits    treatAsRegex=true
    Done

    Type                      swap
    Wait For Line On Uart     Swap file off[.]    treatAsRegex=true
    Done

    Write Line To Uart        sudo swap auto off    waitForEcho=false
    Answer                    Password    ${PW}
    Wait For Line On Uart     Swap.Auto off.
    Type                      meminfo
    Wait For Line On Uart     Swap[ ]+: 0 of 0 KB, 0 KB paged out [(]Swap.Auto off[)]    treatAsRegex=true
    Done
