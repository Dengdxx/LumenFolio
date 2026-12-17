#pragma once

#include "sdkconfig.h"

#define CFG_TUD_ENABLED                 1
#define CFG_TUD_DWC2_SLAVE_ENABLE       1
#define CFG_TUSB_OS                     OPT_OS_FREERTOS
#define CFG_TUD_ENDPOINT0_SIZE          64

#define CFG_TUD_CDC                     1
#define CFG_TUD_CDC_RX_BUFSIZE          256
#define CFG_TUD_CDC_TX_BUFSIZE          512
#define CFG_TUD_CDC_EP_BUFSIZE          64

#define CFG_TUD_MSC                     1
#define CFG_TUD_MSC_BUFSIZE             4096

#define CFG_TUD_HID                     0
#define CFG_TUD_MIDI                    0
#define CFG_TUD_VENDOR                  0
#define CFG_TUD_MTP                     0
#define CFG_TUD_ECM_RNDIS               0
#define CFG_TUD_NCM                     0
#define CFG_TUD_DFU                     0
#define CFG_TUD_DFU_RUNTIME             0
#define CFG_TUD_BTH                     0

#define CFG_TUSB_DEBUG                  0
#define CFG_TUSB_MEM_ALIGN              TU_ATTR_ALIGNED(4)
