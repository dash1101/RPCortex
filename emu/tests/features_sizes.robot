*** Comments ***
`features` lists every feature with what it costs on this board, measured, and
says which are in this image; on a Pico, which does not switch images itself
(RPC_FEATURE_SWITCH=0), `features available` says the image is changed from a
computer; and `driver`, whose feature the Pico's standard image leaves out, says so.
#
#     emu/run-tests.sh emu/tests/features_sizes.robot
#
# The figures are the ones tools/features.py measured (featuretab.inc), so the
# test checks their shape, not their values: microSD is in a Pico's standard
# image and costs kilobytes, tabs is out, and the line naming the build they
# were measured at is there. It failed on images from before the sizes.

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
Lists Each Feature With Its Cost
    [Timeout]                 10 minutes
    Boot RPCortex
    Set Up And Log In

    Type                      features
    Wait For Line On Uart     sd\\s.*in.*[0-9]+ KB    treatAsRegex=true
    Wait For Line On Uart     tabs\\s.*out.*[0-9]+ KB    treatAsRegex=true
    Wait For Line On Uart     Measured at build
    Done

    Type                      features available
    Wait For Line On Uart     the image is changed from a computer
    Done

    Type                      driver
    Wait For Line On Uart     This image was built without drivers
    Done
