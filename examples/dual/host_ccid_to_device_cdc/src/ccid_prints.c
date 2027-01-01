#include "tusb.h"
#include "console.h"

#include "ccid_prints.h"

void print_ccid_desc(const ccidh_reader_descriptor_t* rdr_desc) {
  console_println("--- Smart Card Device Class Descriptor --------------------");
  console_println("  bLength            9");
  console_println("  bDescriptorType    0x04");
  console_println("  bcdCCID            %u.%u", (uint8_t) (rdr_desc->bcdCCID >> 8), (uint8_t) rdr_desc->bcdCCID);
  console_println("  bMaxSlotIndex      %u",     rdr_desc->bMaxSlotIndex);
  console_println("  bVoltageSupport    %u",     rdr_desc->bVoltageSupport);
    console_printf("    ");
  if (rdr_desc->bVoltageSupport & 0x01)
   console_printf("5.0V ");
  if (rdr_desc->bVoltageSupport & 0x02)
   console_printf("3.0V ");
  if (rdr_desc->bVoltageSupport & 0x04)
   console_printf("1.8V ");
  console_println("");
  console_println("  dwProtocols        %lu", rdr_desc->dwProtocols);
   console_printf("    ");
  if (rdr_desc->dwProtocols & 0x01)
   console_printf("T=0 ");
  if (rdr_desc->dwProtocols & 0x02)
   console_printf("T=1 ");
  console_println("");
  console_println("  dwDefaultClock     %lu kHz", rdr_desc->dwDefaultClock);
  console_println("  dwMaximumClock     %lu kHz", rdr_desc->dwMaximumClock);
  console_println("  bNumClockSupported %u",      rdr_desc->bNumClockSupported);
  console_println("  dwDataRate         %lu bps", rdr_desc->dwDataRate);
  console_println("  dwMaxDataRate      %lu bps", rdr_desc->dwMaxDataRate);
  console_println("  bNumDataRatesSupp. %u",      rdr_desc->bNumDataRatesSupported);
  console_println("  dwMaxIFSD          0x%08lx", rdr_desc->dwMaxIFSD);
  console_println("  dwSyncProtocols    0x%08lx", rdr_desc->dwSynchProtocols);
  console_println("  dwMechanical       0x%08lx", rdr_desc->dwMechanical);
  if (rdr_desc->dwMechanical == 0x00)
    console_println("    (No mechanism)");
  if (rdr_desc->dwMechanical & 0x01)
    console_println("    Card accept mechanism");
  if (rdr_desc->dwMechanical & 0x02)
    console_println("    Card ejection mechanism");
  if (rdr_desc->dwMechanical & 0x04)
    console_println("    Card capture mechanism");
  if (rdr_desc->dwMechanical & 0x08)
    console_println("        Card lock/unlock mechanism");
  console_println("  dwFeatures         0x%08lx", rdr_desc->dwFeatures);
  console_println("  dwMaxCCIDMsgLen    0x%08lx", rdr_desc->dwMaxCCIDMessageLength);
  console_println("  bClassGetResponse  %u",      rdr_desc->bClassGetResponse);
  console_println("  bClassEnvelope     %u",      rdr_desc->bClassEnvelope);
  console_println("  wLcdLayout         0x%04x",  rdr_desc->wLcdLayout);
  console_println("  bPINSupport        %u",      rdr_desc->bPINSupport);
  console_println("  bMaxCCIDBusySlots  %u",      rdr_desc->bMaxCCIDBusySlots);
  console_println("------------------------------------------------------------");
}

void print_ccid_card_status(const uint8_t slotIndex, const ccid_slot_status_t* status) {
  console_println("--- CCID Card/Slot Status: [at reader's slot #%u] -----------", slotIndex);
  if (status->bMessageType == 0x00) {
    console_println("  STALE");
    console_println("------------------------------------------------------------");
    return;
  }
  console_println("  bClockStatus 0x%02x", status->bClockStatus);
  if (status->bClockStatus == 0x00)
    console_println("    Clock running");
  else if (status->bClockStatus == 0x01)
    console_println("    Clock stopped in state L");
  else if (status->bClockStatus == 0x02)
    console_println("    Clock stopped in state H");
  else if (status->bClockStatus == 0x03)
    console_println("    Clock stopped in unknown state");
  console_println("------------------------------------------------------------");
}

void print_ccid_slot_parameters(const uint8_t slotIndex, const ccid_slot_parameters_t* parameters) {
  console_println("--- CCID Card/Slot Parameters: [at reader's slot #%u] -------", slotIndex);
  if (parameters->bMessageType == 0x00) {
    console_println("  STALE");
    console_println("------------------------------------------------------------");
    return;
  }
  console_println("  bProtocolNum     0x%02x", parameters->bProtocolNum);
  if (parameters->bProtocolNum == 0x00)
    console_println("    T=0");
  else if (parameters->bProtocolNum == 0x01)
    console_println("    T=1");
  console_println("  bmFindexDindex   0x%02x", parameters->bmFindexDindex);
  console_println("  bmTCCKS          0x%02x", parameters->bmTCCKS);
  if (parameters->bmTCCKS == 0b00000000)
    console_println("    direct convention");
  else if (parameters->bmTCCKS == 0b00000010)
    console_println("    inverse convention");
  console_println("  bGuardTime       0x%02x", parameters->bGuardTime);
  console_println("    %u etu", 12+(parameters->bGuardTime % 255));
  console_println("  bmWaitingInteger 0x%02x", parameters->bmWaitingInteger);
  console_println("  bClockStop       0x%02x", parameters->bClockStop);
  if (parameters->bClockStop == 0x00)
    console_println("    Stopping the clock is not allowed ");
  else if (parameters->bClockStop == 0x01)
    console_println("    Stop with clock signal Low");
  else if (parameters->bClockStop == 0x02)
    console_println("    Stop with clock signal High ");
  else if (parameters->bClockStop == 0x03)
    console_println("    Stop with clock either High or Low");
  if (parameters->bProtocolNum == 0x01) {
    console_println("  bIFSC_T1         0x%02x", parameters->bIFSC_T1);
    console_println("  bNadValue_T1     0x%02x", parameters->bNadValue_T1);
  console_println("------------------------------------------------------------");
  }
}
