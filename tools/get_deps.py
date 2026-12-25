#!/usr/bin/env python3
import argparse
import os
import sys
import subprocess
from pathlib import Path
from multiprocessing import Pool

# Mandatory Dependencies that is always fetched
# path, url, commit, family (Alphabet sorted by path)
deps_mandatory = {
    'lib/fatfs': ['https://github.com/abbrev/fatfs.git',
                  '30ca13c62615df0d2e9104ab41256985b96590c1',
                  'all'],
    'lib/FreeRTOS-Kernel': ['https://github.com/FreeRTOS/FreeRTOS-Kernel.git',
                            '9b777ae5c5b8e9e456065a00294d1e5f5f9facf5',
                            'all'],
    'lib/lwip': ['https://github.com/lwip-tcpip/lwip.git',
                 '159e31b689577dbf69cf0683bbaffbd71fa5ee10',
                 'all'],
    'lib/threadx': ['https://github.com/eclipse-threadx/threadx.git',
                    '4b6e8100d932a3a67b34c6eb17f84f3bffb9e2ae',
                    'all'],
    'tools/uf2': ['https://github.com/microsoft/uf2.git',
                  'c594542b2faa01cc33a2b97c9fbebc38549df80a',
                  'all'],
}

# Optional Dependencies per family, or fetched by path
# path, url, commit, family (Alphabet sorted by path)
deps_optional = {
    'hw/mcu/allwinner': ['https://github.com/hathach/allwinner_driver.git',
                         '8e5e89e8e132c0fd90e72d5422e5d3d68232b756',
                         'f1c100s'],
    'hw/mcu/analog/msdk' : ['https://github.com/analogdevicesinc/msdk.git',
                             'b20b398d3e5e2007594e54a74ba3d2a2e50ddd75',
                             'maxim'],
    'hw/mcu/bridgetek/ft9xx/ft90x-sdk': ['https://github.com/BRTSG-FOSS/ft90x-sdk.git',
                                         '03f74eac84645178fdde7f2e5ca9acdcb7bd9dcd',
                                         'ft9xx'],
    'hw/mcu/broadcom': ['https://github.com/adafruit/broadcom-peripherals.git',
                        '08370086080759ed54ac1136d62d2ad24c6fa267',
                        'broadcom_32bit broadcom_64bit'],
    'hw/mcu/gd/nuclei-sdk': ['https://github.com/Nuclei-Software/nuclei-sdk.git',
                             '7eb7bfa9ea4fbeacfafe1d5f77d5a0e6ed3922e7',
                             'gd32vf103'],
    'hw/mcu/geehy/APM32F0xx_SDK': ['https://github.com/GeehySemi/APM32F0xx_SDK.git',
                                    'cfc1fe826e1869133de86d4c6b298fc153e6bc32',
                                    'apm32f0xx'],
    'hw/mcu/geehy/APM32F10x_SDK': ['https://github.com/GeehySemi/APM32F10x_SDK.git',
                                    'cb084dd9ce994cc6fc449f692cdc78f34d7e2edb',
                                    'apm32f10x'],
    'hw/mcu/infineon/mtb-xmclib-cat3': ['https://github.com/Infineon/mtb-xmclib-cat3.git',
                                        'daf5500d03cba23e68c2f241c30af79cd9d63880',
                                        'xmc4000'],
    'hw/mcu/microchip': ['https://github.com/hathach/microchip_driver.git',
                         '9e8b37e307d8404033bb881623a113931e1edf27',
                         'sam3x samd11 samd21 samd51 samd5x_e5x same5x same7x samd2x_l2x samg'],
    'hw/mcu/mindmotion/mm32sdk': ['https://github.com/hathach/mm32sdk.git',
                                  'b93e856211060ae825216c6a1d6aa347ec758843',
                                  'mm32'],
    'hw/mcu/nordic/nrfx': ['https://github.com/NordicSemiconductor/nrfx.git',
                           '11f57e578c7feea13f21c79ea0efab2630ac68c7',
                           'nrf'],
    'hw/mcu/nuvoton': ['https://github.com/majbthrd/nuc_driver.git',
                       '2204191ec76283371419fbcec207da02e1bc22fa',
                       'nuc100_120 nuc121_125 nuc126 nuc505'],
    'hw/mcu/nxp/lpcopen': ['https://github.com/hathach/nxp_lpcopen.git',
                           'b41cf930e65c734d8ec6de04f1d57d46787c76ae',
                           'lpc11 lpc13 lpc15 lpc17 lpc18 lpc40 lpc43'],
    'hw/mcu/nxp/mcuxsdk-core': ['https://github.com/nxp-mcuxpresso/mcuxsdk-core',
                            '0c5c6b16deb211110e06bde896cdff59ab213e16',
                            'imxrt kinetis_k32l lpc51 lpc55 mcx'],
    'hw/mcu/nxp/mcux-sdk': ['https://github.com/nxp-mcuxpresso/mcux-sdk',
                            'a1bdae309a14ec95a4f64a96d3315a4f89c397c6',
                            'kinetis_k kinetis_kl lpc54 rw61x'],
    'hw/mcu/nxp/mcux-devices-kinetis': ['https://github.com/nxp-mcuxpresso/mcux-devices-kinetis',
                            '98a155e666c54f396e528ec3131f27a5d5b71f76',
                            'kinetis_k32l'],
    'hw/mcu/nxp/mcux-devices-lpc': ['https://github.com/nxp-mcuxpresso/mcux-devices-lpc',
                            '8096b783ec09d0d1c8629025a5f9d8e7df26e520',
                            'lpc51 lpc55'],
    'hw/mcu/nxp/mcux-devices-mcx': ['https://github.com/nxp-mcuxpresso/mcux-devices-mcx',
                            'ada1c97c761123ec0c179bb9bb9f744bf9a11475',
                            'mcx'],
    'hw/mcu/nxp/mcux-devices-rt': ['https://github.com/nxp-mcuxpresso/mcux-devices-rt',
                            'dba2b523c9df61f3330bd186242f8210a8e47c45',
                            'imxrt'],
    'hw/mcu/puya/PY32F071_Firmware': ['https://github.com/OpenPuya/PY32F071_Firmware.git',
                                      '73e384cddce63e3019de41d9b6af17dfc96fa536',
                                      'py32f0'],
    'hw/mcu/puya/PY32F072_Firmware': ['https://github.com/OpenPuya/PY32F072_Firmware.git',
                                      'bc3a6cdbece335a27abb8b51e6fc4911f5116185',
                                      'py32f0'],
    'hw/mcu/raspberry_pi/FreeRTOS-Kernel': ['https://github.com/raspberrypi/FreeRTOS-Kernel.git',
                                           '4f7299d6ea746b27a9dd19e87af568e34bd65b15',
                                           'rp2040'],
    'hw/mcu/raspberry_pi/Pico-PIO-USB': ['https://github.com/sekigon-gonnoc/Pico-PIO-USB.git',
                                         'b186e36bea0f3bcc2ee94ca1fa81e7f71281443a',
                                         'rp2040'],
    'hw/mcu/renesas/fsp': ['https://github.com/renesas/fsp.git',
                           'edcc97d684b6f716728a60d7a6fea049d9870bd6',
                           'ra'],
    'hw/mcu/renesas/rx': ['https://github.com/kkitayam/rx_device.git',
                          '706b4e0cf485605c32351e2f90f5698267996023',
                          'rx'],
    'hw/mcu/silabs/cmsis-dfp-efm32gg12b': ['https://github.com/cmsis-packs/cmsis-dfp-efm32gg12b.git',
                                           'f1c31b7887669cb230b3ea63f9b56769078960bc',
                                           'efm32'],
    'hw/mcu/sony/cxd56/spresense-exported-sdk': ['https://github.com/sonydevworld/spresense-exported-sdk.git',
                                                 '2ec2a1538362696118dc3fdf56f33dacaf8f4067',
                                                 'cxd56'],
    'hw/mcu/st/cmsis_device_c0': ['https://github.com/STMicroelectronics/cmsis_device_c0.git',
                                  '517611273f835ffe95318947647bc1408f69120d',
                                  'stm32c0'],
    'hw/mcu/st/cmsis_device_f0': ['https://github.com/STMicroelectronics/cmsis_device_f0.git',
                                  'cbb5da5d48b4b5f2efacdc2f033be30f9d29889f',
                                  'stm32f0'],
    'hw/mcu/st/cmsis_device_f1': ['https://github.com/STMicroelectronics/cmsis_device_f1.git',
                                  'c8e9a4a4f16b6d2cb2a2083cbe5161025280fb22',
                                  'stm32f1'],
    'hw/mcu/st/cmsis_device_f2': ['https://github.com/STMicroelectronics/cmsis_device_f2.git',
                                  '49321f1e4d2bd3e65687b37f2652a28ea7983674',
                                  'stm32f2'],
    'hw/mcu/st/cmsis_device_f3': ['https://github.com/STMicroelectronics/cmsis_device_f3.git',
                                  '5558e64e3675a1e1fcb1c71f468c7c407c1b1134',
                                  'stm32f3'],
    'hw/mcu/st/cmsis_device_f4': ['https://github.com/STMicroelectronics/cmsis_device_f4.git',
                                  '3c77349ce04c8af401454cc51f85ea9a50e34fc1',
                                  'stm32f4'],
    'hw/mcu/st/cmsis_device_f7': ['https://github.com/STMicroelectronics/cmsis_device_f7.git',
                                  '2352e888e821aa0f4fe549bd5ea81d29c67a3222',
                                  'stm32f7'],
    'hw/mcu/st/cmsis_device_g0': ['https://github.com/STMicroelectronics/cmsis_device_g0.git',
                                  'f484fe852535f913a02ee79787eafa74dd7f9488',
                                  'stm32g0'],
    'hw/mcu/st/cmsis_device_g4': ['https://github.com/STMicroelectronics/cmsis_device_g4.git',
                                  '7c39c32593b03764aaa57531588b8bf7cdd443a5',
                                  'stm32g4'],
    'hw/mcu/st/cmsis_device_h7': ['https://github.com/STMicroelectronics/cmsis_device_h7.git',
                                  '45b818cab6ee2806e3a27c80e330957223424392',
                                  'stm32h7'],
    'hw/mcu/st/cmsis_device_h7rs': ['https://github.com/STMicroelectronics/cmsis_device_h7rs.git',
                                  '57ea11f70ebf1850e1048989d665c9070f0bb863',
                                  'stm32h7rs'],
    'hw/mcu/st/cmsis_device_h5': ['https://github.com/STMicroelectronics/cmsis_device_h5.git',
                                  '884b8dc78e41cbfca008363342b17f4a9e8641f7',
                                  'stm32h5'],
    'hw/mcu/st/cmsis_device_l0': ['https://github.com/STMicroelectronics/cmsis_device_l0.git',
                                  '7b7ae8cd71437331e1d7824f157d00c7bb4a5044',
                                  'stm32l0'],
    'hw/mcu/st/cmsis_device_l1': ['https://github.com/STMicroelectronics/cmsis_device_l1.git',
                                  'a23ade4ccf14012085fedf862e33a536ab7ed8be',
                                  'stm32l1'],
    'hw/mcu/st/cmsis_device_l4': ['https://github.com/STMicroelectronics/cmsis_device_l4.git',
                                  'a2530753e86dd326a75467d28feb92e2ba7d0df2',
                                  'stm32l4'],
    'hw/mcu/st/cmsis_device_l5': ['https://github.com/STMicroelectronics/cmsis_device_l5.git',
                                  '7d9a51481f0e6c376e62c3c849e6caf652c66482',
                                  'stm32l5'],
    'hw/mcu/st/cmsis_device_n6': ['https://github.com/STMicroelectronics/cmsis-device-n6.git',
                                  '7bcdc944fbf7cf5928d3c1d14054ca13261d33ec',
                                  'stm32n6'],
    'hw/mcu/st/cmsis-device-u0': ['https://github.com/STMicroelectronics/cmsis-device-u0.git',
                                  'e3a627c6a5bc4eb2388e1885a95cc155e1672253',
                                  'stm32u0'],
    'hw/mcu/st/cmsis_device_u5': ['https://github.com/STMicroelectronics/cmsis_device_u5.git',
                                  '6e67187dec98035893692ab2923914cb5f4e0117',
                                  'stm32u5'],
    'hw/mcu/st/cmsis_device_wb': ['https://github.com/STMicroelectronics/cmsis_device_wb.git',
                                  'cda2cb9fc4a5232ab18efece0bb06b0b60910083',
                                  'stm32wb'],
    'hw/mcu/st/cmsis-device-wba': ['https://github.com/STMicroelectronics/cmsis-device-wba.git',
                                   '647d8522e5fd15049e9a1cc30ed19d85e5911eaf',
                                   'stm32wba'],
    'hw/mcu/st/stm32c5xx-dfp': ['https://github.com/STMicroelectronics/stm32c5xx-dfp.git',
                                  '6d0940882511d9430f83af9bd3da6bcb77f79239',
                                  'stm32c5'],
    'hw/mcu/st/stm32-mfxstm32l152': ['https://github.com/STMicroelectronics/stm32-mfxstm32l152.git',
                                     '7f4389efee9c6a655b55e5df3fceef5586b35f9b',
                                     'stm32h7'],
    'hw/mcu/st/stm32-tcpp0203': ['https://github.com/STMicroelectronics/stm32-tcpp0203.git',
                                 '9918655bff176ac3046ccf378b5c7bbbc6a38d15',
                                 'stm32h5 stm32h7rs stm32n6'],
    'hw/mcu/st/stm32c0xx_hal_driver': ['https://github.com/STMicroelectronics/stm32c0xx_hal_driver.git',
                                       'c283b143bef6bdaacf64240ee6f15eb61dad6125',
                                       'stm32c0'],
    'hw/mcu/st/stm32f0xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f0xx_hal_driver.git',
                                       '94399697cb5eeaf8511b81b7f50dc62f0a5a3f6c',
                                       'stm32f0'],
    'hw/mcu/st/stm32f1xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f1xx_hal_driver.git',
                                       '18074e3e5ecad0b380a5cf5a9131fe4b5ed1b2b7',
                                       'stm32f1'],
    'hw/mcu/st/stm32f2xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f2xx_hal_driver.git',
                                       'ae7b47fe41cf75ccaf65cbf8ee8749b18ba0e0f3',
                                       'stm32f2'],
    'hw/mcu/st/stm32f3xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f3xx_hal_driver.git',
                                       'e098c8c8ce6f426bcee7db3a37c0932ea881eb0b',
                                       'stm32f3'],
    'hw/mcu/st/stm32f4xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f4xx_hal_driver.git',
                                       'b6f0ed3829f3829eb358a2e7417d80bba1a42db7',
                                       'stm32f4'],
    'hw/mcu/st/stm32f7xx_hal_driver': ['https://github.com/STMicroelectronics/stm32f7xx_hal_driver.git',
                                       'e1446fa12ffda80ea1016faf349e45b2047fff12',
                                       'stm32f7'],
    'hw/mcu/st/stm32g0xx_hal_driver': ['https://github.com/STMicroelectronics/stm32g0xx_hal_driver.git',
                                       'a248a9e484d58943b46c68f6c49b4b276778bd59',
                                       'stm32g0'],
    'hw/mcu/st/stm32g4xx_hal_driver': ['https://github.com/STMicroelectronics/stm32g4xx_hal_driver.git',
                                       '10138a41749ea62d53ecab65b2bc2a950acc04d2',
                                       'stm32g4'],
    'hw/mcu/st/stm32h7xx_hal_driver': ['https://github.com/STMicroelectronics/stm32h7xx_hal_driver.git',
                                       'dbfb749f229e1aa89e50b54229ca87766e180d2d',
                                       'stm32h7'],
    'hw/mcu/st/stm32h7rsxx_hal_driver': ['https://github.com/STMicroelectronics/stm32h7rsxx-hal-driver.git',
                                       '9e83b95ae0f70faa067eddce2da617d180937f9b',
                                       'stm32h7rs'],
    'hw/mcu/st/stm32h5xx_hal_driver': ['https://github.com/STMicroelectronics/stm32h5xx_hal_driver.git',
                                       '3c84eaa6000ab620be01afbcfba2735389afe09b',
                                       'stm32h5'],
    'hw/mcu/st/stm32l0xx_hal_driver': ['https://github.com/STMicroelectronics/stm32l0xx_hal_driver.git',
                                       '65da4cd8a10ad859ec8d9cd71f3f6c50735bd473',
                                       'stm32l0'],
    'hw/mcu/st/stm32l1xx_hal_driver': ['https://github.com/STMicroelectronics/stm32l1xx_hal_driver.git',
                                       '54f0b7568ce2acb33d090c70c897ee32229c1d32',
                                       'stm32l1'],
    'hw/mcu/st/stm32l4xx_hal_driver': ['https://github.com/STMicroelectronics/stm32l4xx_hal_driver.git',
                                       '3e039bbf62f54bbd834d578185521cff80596efe',
                                       'stm32l4'],
    'hw/mcu/st/stm32l5xx_hal_driver': ['https://github.com/STMicroelectronics/stm32l5xx_hal_driver.git',
                                       '3340b9a597bcf75cc173345a90a74aa2a4a37510',
                                       'stm32l5'],
    'hw/mcu/st/stm32n6xx_hal_driver': ['https://github.com/STMicroelectronics/stm32n6xx-hal-driver.git',
                                       'bc6c41f8f67d61b47af26695d0bf67762a000666',
                                       'stm32n6'],
    'hw/mcu/st/stm32u0xx_hal_driver': ['https://github.com/STMicroelectronics/stm32u0xx-hal-driver.git',
                                       'cbfb5ac654256445237fd32b3587ac6a238d24f1',
                                       'stm32u0'],
    'hw/mcu/st/stm32u5xx_hal_driver': ['https://github.com/STMicroelectronics/stm32u5xx_hal_driver.git',
                                       '2c5e2568fbdb1900a13ca3b2901fdd302cac3444',
                                       'stm32u5'],
    'hw/mcu/st/stm32wbxx_hal_driver': ['https://github.com/STMicroelectronics/stm32wbxx_hal_driver.git',
                                       'd60dd46996876506f1d2e9abd6b1cc110c8004cd',
                                       'stm32wb'],
    'hw/mcu/st/stm32wbaxx_hal_driver': ['https://github.com/STMicroelectronics/stm32wbaxx_hal_driver.git',
                                       '9442fbb71f855ff2e64fbf662b7726beba511a24',
                                       'stm32wba'],
    'hw/mcu/st/stm32c5xx-drivers': ['https://github.com/STMicroelectronics/stm32c5xx-drivers.git',
                                       '79b901285a7efeaf87c4c25db81d24cb5d8c9465',
                                       'stm32c5'],
    'hw/mcu/ti': ['https://github.com/hathach/ti_driver.git',
                  '083944907e7d08fcb1f614b47598ce45935b8da1',
                  'msp430 msp432e4 tm4c'],
    'hw/mcu/wch/ch32v103': ['https://github.com/openwch/ch32v103.git',
                            'ff367d8fec5c9f40029355b2806cd059d9508e4e',
                            'ch32v10x'],
    'hw/mcu/wch/ch32v20x': ['https://github.com/openwch/ch32v20x.git',
                            'b375bbbc7dfe8642d6fb7c17e6d3207ee1c3c9c1',
                            'ch32v20x'],
    'hw/mcu/wch/ch32v307': ['https://github.com/openwch/ch32v307.git',
                            '8b3699d9e4eafc3102e382b74266a1165a2bb584',
                            'ch32v30x'],
    'hw/mcu/wch/ch32v407_ch32v467': ['https://github.com/openwch/ch32v407_ch32v467.git',
                                     '17394a1f9aa484c9b2ca0c9fdfe5730ec31c06c7',
                                     'ch32v4x7'],
    'hw/mcu/wch/ch32f20x': ['https://github.com/openwch/ch32f20x.git',
                            '77c4095087e5ed2c548ec9058e655d0b8757663b',
                            'ch32f20x'],
    'hw/mcu/wch/ch32h417': ['https://github.com/openwch/ch32h417.git',
                            'a0a56fa830b860297a64a72315a731b71c841329',
                            'ch32h417'],
    'hw/mcu/wch/ch569': ['https://github.com/openwch/ch569.git',
                         '0424d2968d1f9802e91b9cc4b72bad75f82b342b',
                         'ch569'],
    'hw/mcu/wch/ch583': ['https://github.com/openwch/ch583.git',
                         'bd508ad7ceed48377619837051412a651952857f',
                         'ch583'],
    'hw/mcu/wch/ch32x035': ['https://github.com/openwch/ch32x035.git',
                            'c6253942b29ff2a3f5e2829182a874afffa45881',
                            'ch32x035'],
    'hw/mcu/artery/at32f403a_407': ['https://github.com/ArteryTek/AT32F403A_407_Firmware_Library.git',
                                    'f2cb360c3d28fada76b374308b8c4c61d37a090b',
                                    'at32f403a_407'],
    'hw/mcu/artery/at32f415': ['https://github.com/ArteryTek/AT32F415_Firmware_Library.git',
                               '716f545aa1290ff144ccf023a8e797b951e1bc8e',
                               'at32f415'],
    'hw/mcu/artery/at32f435_437': ['https://github.com/ArteryTek/AT32F435_437_Firmware_Library.git',
                                   '25439cc6650a8ae0345934e8707a5f38c7ae41f8',
                                   'at32f435_437'],
    'hw/mcu/artery/at32f423': ['https://github.com/ArteryTek/AT32F423_Firmware_Library.git',
                               '2afa7f12852e57a9e8aab3a892c641e1a8635a18',
                               'at32f423'],
    'hw/mcu/artery/at32f402_405': ['https://github.com/ArteryTek/AT32F402_405_Firmware_Library.git',
                                   '4424515c2663e82438654e0947695295df2abdfe',
                                   'at32f402_405'],
    'hw/mcu/artery/at32f425': ['https://github.com/ArteryTek/AT32F425_Firmware_Library.git',
                               '620233e1357d5c1b7e2bde6b9dd5196822b91817',
                               'at32f425'],
    'hw/mcu/artery/at32f413': ['https://github.com/ArteryTek/AT32F413_Firmware_Library.git',
                               'f6fe62dfec9fd40c5b63d92fc5ef2c2b5e77a450',
                               'at32f413'],
    'hw/mcu/artery/at32f45x': ['https://github.com/ArteryTek/AT32F45x_Firmware_Library.git',
                               '3d4a1b38be8ebac292e2350ca53bc4bfa4430233',
                               'at32f45x'],
    'hw/mcu/hpmicro/hpm_sdk': ['https://github.com/hpmicro/hpm_sdk',
                               '8d2af741ecc4aaa82d7ee395dc1ce25d7070c3ff',
                               'hpmicro'],
    'lib/CMSIS_5': ['https://github.com/ARM-software/CMSIS_5.git',
                    '2b7495b8535bdcb306dac29b9ded4cfb679d7e5c',
                    'kinetis_k kinetis_kl lpc54 rw61x mm32 msp432e4 nrf samd2x_l2x '
                    'lpc11 lpc13 lpc15 lpc17 lpc18 lpc40 lpc43 '
                    'stm32c0 stm32f0 stm32f1 stm32f2 stm32f3 stm32f4 stm32f7 stm32g0 stm32g4 stm32h5 '
                    'stm32h7 stm32h7rs stm32l0 stm32l1 stm32l4 stm32l5 stm32u0 stm32u5 stm32wb stm32wba '
                    'sam3x samd11 samd21 samd2x_l2x samd51 samd5x_e5x same5x same7x samg '
                    'tm4c efm32'],
    'lib/CMSIS_6': ['https://github.com/ARM-software/CMSIS_6.git',
                    '6f0a58d01aa9bd2feba212097f9afe7acd991d52',
                    'imxrt kinetis_k32l ra stm32n6 lpc51 lpc55 mcx stm32c5 synergy'],
    # fetched by path, or for -D SYSVIEW=<level>: just traced builds need it
    'lib/SystemView': ['https://github.com/SEGGERMicro/SystemView.git',
                       '92ca7a810c5765ba64911919acd511c61b6b083f',
                       ''],
    'lib/sct_neopixel': ['https://github.com/gsteiert/sct_neopixel.git',
                         'e73e04ca63495672d955f9268e003cffe168fcd8',
                         'lpc55'],
    # local size tooling only (tools/code_size.py, <ex>-linkermap): no family builds with it
    'tools/linkermap': ['https://github.com/hathach/linkermap.git',
                        '89b42dd5b6e5d1874769fb74e2d7b557a225213c',
                        ''],
}

# Files to remove after cloning to avoid conflicts with TinyUSB's custom versions
deps_remove_files = {
    'lib/fatfs': ['source/ffconf.h'],
}

# combined 2 deps
deps_all = {**deps_mandatory, **deps_optional}

# TOP is tinyusb root dir
TOP = Path(__file__).parent.parent.resolve()
DEPS_RST = TOP / 'docs/reference/dependencies.rst'


def rst_table(headers, rows):
    """Sphinx simple table: columns two spaces apart, header at least two wider than its text."""
    rows = [[c.strip() for c in r] for r in rows]
    widths = [max([len(h) + 2] + [len(r[i]) for r in rows]) for i, h in enumerate(headers)]
    rule = '  '.join('=' * w for w in widths)
    line = lambda cells: '  '.join(c.ljust(w) for c, w in zip(cells, widths)).rstrip()
    return '\n'.join([rule, line(headers), rule, *(line(r) for r in rows), rule])


def gen_doc(path=DEPS_RST):
    rows = [[d, url, commit, families] for d, (url, commit, families) in sorted(deps_all.items())]
    Path(path).write_text(f"""\
************
Dependencies
************

MCU low-level peripheral drivers and external libraries for building TinyUSB examples

{rst_table(['Local Path', 'Repo', 'Commit', 'Required by'], rows)}
""")


def dep_head(path):
    """The commit a dependency's checkout is detached at, read from its .git/HEAD without git;
    None for a branch (`ref: ...`) or no readable HEAD."""
    try:
        head = (TOP / path / '.git' / 'HEAD').read_text().strip()
    except OSError:
        return None
    return None if head.startswith('ref:') else head


# repository-locating subset of `git rev-parse --local-env-vars`; config and transport vars stay
GIT_REPO_ENV = ('GIT_DIR', 'GIT_WORK_TREE', 'GIT_IMPLICIT_WORK_TREE', 'GIT_COMMON_DIR', 'GIT_INDEX_FILE',
                'GIT_OBJECT_DIRECTORY', 'GIT_ALTERNATE_OBJECT_DIRECTORIES', 'GIT_SHALLOW_FILE',
                'GIT_GRAFT_FILE', 'GIT_PREFIX')


def print_safe(text):
    # a strict narrow stdout (cp1252 when piped on Windows) cannot take U+FFFD or a path's
    # characters: replace what it cannot represent rather than lose the git result
    enc = getattr(sys.stdout, 'encoding', None)
    enc = enc if isinstance(enc, str) and enc else 'utf-8'
    print(text.encode(enc, errors='replace').decode(enc))


def run_cmd(cmd):
    # a hook's inherited GIT_DIR and friends outrank -C and would name the enclosing repo
    env = {k: v for k, v in os.environ.items() if k not in GIT_REPO_ENV}
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
    title = f'Command Error: {subprocess.list2cmdline([str(arg) for arg in cmd])}'
    if r.returncode != 0:
        print_safe(title)
        print_safe(r.stdout.decode("utf-8", errors="replace"))
    return r


def get_a_dep(d):
    if d not in deps_all.keys():
        print(f'{d} is not found in dependency list')
        return 1
    url = deps_all[d][0]
    commit = deps_all[d][1]
    families = deps_all[d][2]

    print(f'cloning {d} with {url}')

    p = Path(TOP / d)
    git_cmd = ["git", "-C", str(p)]

    # Init git deps if not initialized. Checking only p.exists() lets git -C walk
    # up to TinyUSB's repository when an empty dependency directory is present.
    if not (p / '.git').exists():
        p.mkdir(parents=True, exist_ok=True)
        if run_cmd([*git_cmd, "init"]).returncode != 0 or not (p / '.git').exists():
            return 1
        if run_cmd([*git_cmd, "remote", "add", "origin", url]).returncode != 0:
            return 1
        head = None
    else:
        # an empty or broken .git lets git -C walk up to TinyUSB's repository as well:
        # touch only a checkout whose own top level is this dependency
        result = run_cmd([*git_cmd, "rev-parse", "--show-toplevel"])
        lines = os.fsdecode(result.stdout).splitlines() if result.returncode == 0 else []
        top = lines[-1].strip() if lines else ''
        if not top or os.path.normcase(os.path.realpath(top)) != os.path.normcase(os.path.realpath(p)):
            print(f'{d}: {p} is not a git checkout of its own (git resolves {top or "no repository"}); '
                  'remove it and rerun')
            return 1
        if run_cmd([*git_cmd, "remote", "get-url", "origin"]).returncode != 0 and \
                run_cmd([*git_cmd, "remote", "add", "origin", url]).returncode != 0:
            return 1
        result = run_cmd([*git_cmd, "rev-parse", "--verify", "HEAD"])
        # a failed verify (unborn HEAD) takes the fetch path; its diagnostic is never decoded
        heads = result.stdout.decode("utf-8", errors="replace").splitlines() if result.returncode == 0 else []
        head = heads[0] if heads else None
        if head is not None and run_cmd([*git_cmd, "reset", "--hard"]).returncode != 0:
            return 1

    if commit != head:
        if run_cmd([*git_cmd, "fetch", "--depth", "1", "origin", commit]).returncode != 0:
            return 1
        if run_cmd([*git_cmd, "checkout", "FETCH_HEAD"]).returncode != 0:
            return 1
    elif dep_head(d) is None:
        # a branch at the pinned commit: detach it, as dep_head() readers expect
        if run_cmd([*git_cmd, "checkout", "--detach"]).returncode != 0:
            return 1

    # Remove files that conflict with TinyUSB's custom versions
    if d in deps_remove_files:
        for f in deps_remove_files[d]:
            fp = p / f
            if fp.exists():
                fp.unlink()

    return 0


def find_family(board):
    bsp_dir = Path(TOP / "hw/bsp")
    for family_dir in bsp_dir.iterdir():
        if family_dir.is_dir():
            board_dir = family_dir / 'boards' / board
            if board_dir.exists():
                return family_dir.name
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('families', nargs='*', default=[],
                        help='Families, or optional dependency paths (e.g. tools/linkermap), to fetch')
    parser.add_argument('-b', '--board', action='append', default=[], help='Boards to fetch')
    parser.add_argument('-D', '--define', action='append', default=[],
                        help='SYSVIEW=<level> (nonzero) also fetches lib/SystemView; others have no effect')
    parser.add_argument('-f1', '--build-flags-on', action='append', default=[], help='Have no effect')
    parser.add_argument('--build-name', default=None, help='Have no effect')
    parser.add_argument('--cflag', action='append', default=[], help='Have no effect')
    # build-matrix entries carry -e for tools/build.py; they reach get_deps.py
    # verbatim (.github/actions/get_deps, build.yml's hil-hfp-iar) and an
    # argparse error here reds the Get Dependencies step of every scoped PR
    parser.add_argument('-e', '--example', action='append', default=[], help='Have no effect')
    parser.add_argument('--gen-doc', nargs='?', const=DEPS_RST, metavar='RST',
                        help=f'write the dependency table for the docs ({DEPS_RST.relative_to(TOP).as_posix()}) and exit, fetching nothing')
    args = parser.parse_args()

    if args.gen_doc:
        gen_doc(args.gen_doc)
        print(f'wrote {args.gen_doc}')
        return 0

    families = args.families
    boards = args.board

    status = 0
    deps = []

    if 'all' in families:
        deps.extend(deps_optional.keys())
    else:
        families = list(families)
        # a traced build (hil_ci_set_matrix.py's sysview legs) compiles the SystemView sources
        if any(k == 'SYSVIEW' and v not in ('', '0') for k, _, v in (d.partition('=') for d in args.define)):
            families.append('lib/SystemView')
        if boards is not None:
            for b in boards:
                f = find_family(b)
                if f is not None:
                    families.append(f)
        for f in families:
            if '/' in f:  # a dependency path rather than a family
                if f not in deps_all:
                    print(f'ERROR: {f} is not in the dependency list')
                    return 1
                if f not in deps:
                    deps.append(f)
                continue
            for d in deps_optional:
                if d not in deps and f in deps_optional[d][2].split():
                    deps.append(d)
        if len(deps) == 0:
            print('WARN: no additional dependencies found for given boards or families')

    # dependency paths alone (no family, no board) fetch just those: the mandatory deps are build inputs
    if not (families and all('/' in f for f in families) and not boards):
        deps.extend(d for d in deps_mandatory if d not in deps)
    with Pool() as pool:
        status = sum(pool.map(get_a_dep, deps))
    return status


if __name__ == "__main__":
    sys.exit(main())
