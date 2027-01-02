#include "hardware/watchdog.h"
#include "bsp/board_api.h"
#include "pico/bootrom.h"

#include "tusb.h"

#include "console.h"
#include "ccid_prints.h"

//------------------------------------------------
// Callback implementations for CCID device driver
//
// This implementation manages incomplete APDU 
// responses requesting APDU GET RESPONSE.
//
// It is a brief, incomplete implementation of an
// APDU driver. APDU is a protocol that travels
// within CCID. The TinyUSB CCID driver transfers
// APDU commands and responses without changes.
//------------------------------------------------

static size_t apdu_buffer_size;
static uint8_t apdu_buffer[1024];
static uint8_t apdu_response_sw[2];

static int last_ccid_time_extension_slot_index = -1;

void tuh_ccid_r2p_cb(uint8_t itf, ccidh_process_rx_status_t process_status, ccid_command_header_t* command, ccid_response_header_t* response) {
  (void) itf;
  (void) process_status;
  (void) command;
  
  static bool apdu_buffer_content_is_partial = false;

  // reset time extension request monitoring
  if (last_ccid_time_extension_slot_index != -1) {
    last_ccid_time_extension_slot_index = -1;
    console_println("");
  }
  
  if (response->bMessageType == CCID_MSG_R2P_DATA_BLOCK) {
    if (!apdu_buffer_content_is_partial)
      apdu_buffer_size = 0;
    
    uint8_t* p_data = ((ccid_data_block_t*) response)->abData;
    size_t ccid_data_size = response->dwLength;
    if (ccid_data_size < 2)
      return;  // TODO: treat this invalid case

    // Extract SW1 and SW2
    apdu_response_sw[0] = p_data[ccid_data_size - 2];
    apdu_response_sw[1] = p_data[ccid_data_size - 1];
    // Store actual APDU data
    size_t apdu_data_size = ccid_data_size - 2;
    memcpy(apdu_buffer + apdu_buffer_size, p_data, apdu_data_size);
    apdu_buffer_size += apdu_data_size;
    
    if (apdu_buffer_size == 0)
      console_println("APDU: response (size=%lu+2 bytes, SW1-SW2=0x%02x%02x)", apdu_buffer_size, apdu_response_sw[0], apdu_response_sw[1]);
    else {
      console_println("APDU: response (size=%lu+2 bytes, SW1-SW2=0x%02x%02x) payload:", apdu_buffer_size, apdu_response_sw[0], apdu_response_sw[1]);
      console_printbuf(apdu_buffer, apdu_buffer_size, 0, "     ");
    }
    
    // Send next GET RESPONSE request if SW1 reports an incomplete response
    // (CCID slot will remain busy, wait_command() will keep waiting).
    apdu_buffer_content_is_partial = (apdu_response_sw[0] == 0x61);
    if (apdu_buffer_content_is_partial) {
      console_println("APDU: response is partial, requesting GET RESPONSE", apdu_buffer_size, apdu_response_sw[0], apdu_response_sw[1]);
      uint8_t get_response_command[] = { 0x00, 0xC0, 0x00, 0x00, 0x00 };
      tuh_ccid_request_xfr_block(0, 0, 0, CCID_MSG_XFER_SHORT_APDU_LEVEL, get_response_command, sizeof(get_response_command));
    }
  }
}

void tuh_ccid_r2p_time_extension_request_cb(uint8_t itf, uint8_t slot_index) {
  (void) itf;

  static uint32_t last_print_ms = 0;

  uint32_t now = tusb_time_millis_api();
  if (last_ccid_time_extension_slot_index == -1) {
    last_ccid_time_extension_slot_index = slot_index;
    console_printf("ICC asks for a time extension...");
    last_print_ms = now;
  } else if (now - last_print_ms > 500){
    console_printf(".");
    last_print_ms = now;
  }
}

// --------------------------------------------------------
// MAIN
// --------------------------------------------------------

// Tasks that must keep getting called
static void main_tasks() {
  tud_cdc_write_flush();
  tud_task();
  tuh_task();
}

static void wait_card(uint8_t itf, uint8_t slot) {
  do {
    main_tasks();
  } while (!tuh_ccid_is_card_sync(itf, slot));
}

static void wait_ms(uint32_t ms) {
  absolute_time_t start_us = get_absolute_time();
  while (get_absolute_time() - start_us < ms*1000) {
    main_tasks();
  }
}

static void ccid_demo() {
  
  /****************************************************************************
  * Print attached reader's descriptor.
  */
  console_println("=================================================================");
  console_println("=== CCID USB DESCRIPTOR                                       ===");
  console_println("=================================================================");
  ccidh_reader_descriptor_t* reader = tuh_ccid_get_reader_descriptor(0);
  print_ccid_desc(reader);
  main_tasks();
  
  /****************************************************************************
  * Init slot (request card_status and card_parameters).
  * 
  * Performs reader initialization, with demonstrative mistakes.
  */
  // This is a pointer, its content will update after the command has a response.
  ccid_slot_status_t* status = tuh_ccid_get_card_status(0, 0);
  // This is a pointer, its content will update after the command has a response.
  ccid_slot_parameters_t* parameters = tuh_ccid_get_card_parameters(0, 0);
  
  // Print before init (will show stale data).
  print_ccid_card_status(0, status);
  print_ccid_slot_parameters(0, parameters);
  main_tasks();
  
  // Bad: Send two commands at once, only first one will work (driver will not
  // send the second one, as it is its responsibility to ensure only one command
  // is pending into a CCID slot).
  console_println("=================================================================");
  console_println("=== CCID demo of sending a command while another is pending : ===");
  console_println("=================================================================");
  tuh_ccid_request_get_slot_status(0, 0);
  tuh_ccid_request_get_parameters(0, 0);
  wait_card(0, 0);
  print_ccid_card_status(0, status);
  print_ccid_slot_parameters(0, parameters);
  main_tasks();
  
  // Bad: Sending a command, other than tuh_ccid_request_get_slot_status or
  // tuh_ccid_request_get_parameters, before the slot is fully initialized, will
  // fail (driver refuses to do so).
  console_println("=================================================================");
  console_println("=== CCID demo of sending a command on an uninitialized slot : ===");
  console_println("=================================================================");
  tuh_ccid_request_icc_power_on(0, 0, CCID_MSG_ICC_POWER_ON_V_AUTO);
  wait_card(0, 0);
  
  // OK: Send two commands, waiting for the first response in between.
  console_println("=================================================================");
  console_println("=== CCID demo of correctly (re-)initializing a slot :         ===");
  console_println("=================================================================");
  tuh_ccid_request_get_slot_status(0, 0);
  wait_card(0, 0);  // <--- wait for response
  tuh_ccid_request_get_parameters(0, 0);
  wait_card(0, 0);
  print_ccid_card_status(0, status);
  print_ccid_slot_parameters(0, parameters);
  main_tasks();
  
  /****************************************************************************
  * Check CCID reader and attached ICC compatibility with demo program.
  * 
  * CCID must support short APDU (or extendend APDU) and automatic voltage selection.
  * ICC must be inserted into the CCID device.
  */
  if (!(reader->dwFeatures & (0x00020000|0x00040000))) {
    console_println("CCID demo only supports short APDU exchange level, but CCID device does not");
    return;
  }
  if (!(reader->dwFeatures & 0x00000008)) {
    console_println("CCID demo only supports automatic voltage selection, but CCID device does not");
    return;
  }
  if ((status->bStatus & CCID_SLOT_STATUS_BM_ICC_STATUS) == CCID_SLOT_STATUS_ICC_NOT_PRESENT) {
    console_println("No ICC inserted into CCID device");
    return;
  }
  
  /** Power on the ICC.
  */
  console_println("=================================================================");
  console_println("=== CCID demo of powering on the ICC :                        ===");
  console_println("=================================================================");
  tuh_ccid_request_icc_power_on(0, 0, CCID_MSG_ICC_POWER_ON_V_AUTO);
  wait_card(0, 0);
  if ((status->bStatus & CCID_SLOT_STATUS_BM_ICC_STATUS) != CCID_SLOT_STATUS_ICC_PRESENT_ACTIVE) {
    console_println("ICC did not activate after ICC POWER ON command");
    return;
  }
  
  /****************************************************************************
  * Send a short APDU command to the ICC.
  *
  * APDU command = SELECT PIV APPLICATION ON SMARTCARD
  */
  console_println("=================================================================");
  console_println("=== CCID demo of activating PIV application on smartcard :    ===");
  console_println("=================================================================");
  
  // Command description:      CLA 0x00   
  // NIST.SP.800-73-4              | INS 0xA4 = SELECT (ISO_7816-4_2005)
  //   Sec 3.1.1                   |     | P12 0x04  0x00 = DATA ELEMENT BY NAME, POSSIBLY TRUNCATED NAME, FIRST OR ONLY OCCURRENCE OF (ISO_7816-4_2005)
  // NIST.SP.800-73pt1-5           |     |     |        Lc 0x09 = length of the application identifier that follows
  //   Sec 2.2                     |     |     |           |     Data = NIST Registered Application Provider (A0 00 00 03 08)
  //                               |     |     |           |     |                             Data += NIST PIX for PIV Card Application (00 00 10 00)
  //                               |     |     |           |     |                             |
  uint8_t select_piv_command[] = { 0x00, 0xA4, 0x04, 0x00, 0x09, 0xA0, 0x00, 0x00, 0x03, 0x08, 0x00, 0x00, 0x10, 0x00 };
  tuh_ccid_request_xfr_block(0, 0, 0, CCID_MSG_XFER_SHORT_APDU_LEVEL, select_piv_command, sizeof(select_piv_command));
  wait_card(0, 0);
  
  /** Send another short APDU command to the ICC. This one will provide a long
  * response, with a 0x61XX SW1-SW2 response trailer, indicating that the APDU
  * driver must send a GET RESPONSE APDU command to get the complete response.
  *
  * A demo APDU driver is implemented directly within the CCID's tuh_ccid_r2p_cb() 
  * application callback in this file. Note that this APDU driver is barely
  * usable as-is and should be fully implemented before fitting into a project.
  *
  * APDU command = GET PIV KEY DATA
  */
  console_println("=================================================================");
  console_println("=== CCID demo of requesting key data (expect long response) : ===");
  console_println("=================================================================");
  
  // Command description: 
  // ISO_7816-4_2005           CLA 0x00
  //   Sec 7.4.2                   | INS 0xCB = GET DATA (bit 1 set to 1, P1-P2 will identify a file)
  // NIST.SP.800-73-4              |     | P12 0x3F  0xFF = THE CURRENT DEDICATED FILE
  //   Sec 3.1.2                   |     |     |        Lc 0x05 = length of the tag list data object identifier that follows
  // NIST.SP.800-73pt1-5           |     |     |           |     0x5C = start of tag list: first item = BER-TLV tag of the data object to be retrieved
  //   Table 3                     |     |     |           |     |     0x03  0x5F  0xC1 (0x01, 0x05, 0x0A, 0x0B, 0x0D - 0x20) = BER-TLV tag of X.509 certificates available on PIV smartcard
  //                               |     |     |           |     |     |
  uint8_t get_data_command[10] = { 0x00, 0xCB, 0x3F, 0xFF, 0x05, 0x5C, 0x03, 0x5F, 0xC1, /* insert last bit of PIV object identifier */ };
  
  // Slot <--> Object mapping, see NIST.SP.800-73pt1-5 Table 3
  uint8_t piv_object_ids[] = { 0x01, 0x05, 0x0A, 0x0B, 0x0D, 0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20 };
  // Usual hexadecimal 'names' of corresponding PIV slots (in same order as in piv_object_ids[])
  uint8_t piv_slots[]      = { 0x9E, 0x9A, 0x9C, 0x9D, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E, 0x8F, 0x90, 0x91, 0x92, 0x93, 0x94, 0x95 };
  // PIV slot that is indeed populated on the smartcard, used later in the demo (PIV hexadecimal 'name' of the slot)
  uint8_t populated_slot = 0x82;
  
  for (uint8_t idx = 0; idx < sizeof(piv_slots); idx++) {
    get_data_command[9] = piv_object_ids[idx];  // Insert PIV object identifier in the command.
    tuh_ccid_request_xfr_block(0, 0, 0, CCID_MSG_XFER_SHORT_APDU_LEVEL, get_data_command, sizeof(get_data_command));
    wait_card(0, 0);
    wait_ms(50);

    if (apdu_response_sw[0] == 0x90 && apdu_response_sw[1] == 0x00) {
      console_println("------------------------------------------------------------");
      console_println("Found key in card's PIV slot %02x", piv_slots[idx]);
      populated_slot = piv_slots[idx];  // save for later in the demo  TODO: check key type as demo provides a working example for P256 only.
      console_printf("Hex dump of the PIV object containing the X.509 DER cert of the key: ");
      for (size_t i = 0; i < apdu_buffer_size; i++) {
        console_printf("%02x", apdu_buffer[i]);
      }
      console_println("");
      console_println("------------------------------------------------------------");
    }
    wait_card(0, 0);
  }
  
  /** Send another series of APDU commands to the ICC. First one will verify the pin
  * and update the security status. Second one will ask perform a ECDH key exchange
  * between a demo public key and a populated slot on the smartcard.
  * 
  * Interestingly if the key is configured for a TOUCH-ALWAYS policy, then the 
  * ICC will ask for an CCID time extension. The ccidh driver handles the request
  * and waits, and also notifies the app with tuh_ccid_r2p_time_extension_request_cb().
  *
  * APDU command = VERIFY
  * followed by
  * APDU command = GENERAL AUTHENTICATE
  */
  
  console_println("=================================================================");
  console_println("=== CCID demo of cryptographic APDU exchange                  ===");
  console_println("===    with PIN and TOUCH verification                        ===");
  console_println("===    ICC asks for a time extension                          ===");
  console_println("=================================================================");
  
  // Command description: 
  // ISO_7816-4_2005              CLA 0x00
  //   Sec 7.5.6                     | INS 0x20 = VERIFY
  // NIST.SP.800-73-4                |     |  P1 0x00 RFU
  //   Sec 3.1.2                     |     |     |  P2 0x80 = 0b10XXXXXX SPECIFIC DEDICATED FILE of qualifier 0bXX00000
  // NIST.SP.800-73pt1-5             |     |     |     |  Lc 0x08 = length of the PIN that follows
  //   Table 3                       |     |     |     |     |     Height bytes of ASCII encoded values (typically 0x30 - 0x39)
  //                                 |     |     |     |     |     |
  uint8_t verify_pin_command[13] = { 0x00, 0x20, 0x00, 0x80, 0x08, /* insert ASCII representation of pin here, 8 chars total, 0xFF padding */ };
  
  uint8_t PIV_PIN[] = "123456";
  memset(&verify_pin_command[5], 0xFF, 8);
  memcpy(&verify_pin_command[5], PIV_PIN, sizeof(PIV_PIN)-1);  // -1 because the PIV_PIN uint8_t[] = "..." is NULL-terminated.
  tuh_ccid_request_xfr_block(0, 0, 0, CCID_MSG_XFER_SHORT_APDU_LEVEL, verify_pin_command, sizeof(verify_pin_command));
  wait_card(0, 0);
  
  // Command description
  // https://nvlpubs.nist.gov/nistpubs/SpecialPublications/NIST.SP.800-73pt2-5.pdf
  //                                                    INS = GENERAL AUTHENTICATE
  //                                                    |     P1 = P-256 (https://doi.org/10.6028/NIST.SP.800-78-5 - table 9)
  //                                                    |     |     P2 = slot number (ISO/IEC 7816-4:2005(E) - section 7.5.1)
  //                                                    |     |     |     Lc = command payload length
  //                                                    |     |     |     |     TAG GROUP START (ISO/IEC 7816-4:2005(E) - table 71; NIST.SP.800-73pt2-5.pdf)
  //                                                    |     |     |     |     |     tag group length
  //                                                    |     |     |     |     |     |     response data object (NIST.SP.800-73pt2-5.pdf)
  //                                                    |     |     |     |     |     |     |     length zero (expected in reply)
  //                                                    |     |     |     |     |     |     |     |     exponential data object for key agreement (NIST.SP.800-73pt2-5.pdf)
  //                                                    |     |     |     |     |     |     |     |     |     length of exponential
  //                                                    |     |     |     |     |     |     |     |     |     |
  //                                                    |     |     |     |     |     |     |     |     |     |    Insert X and Y of decompressed public key here (starting with 0x04)
  //                                                    |     |     |     |     |     |     |     |     |     |    |
  //                                                    V     V     V     V     V     V     V     V     V     V    V */
  static uint8_t key_agreement_command[11+65] = { 0x00, 0x87, 0x11, 0x82, 0x47, 0x7C, 0x45, 0x82, 0x00, 0x85, 65, /* insert X and Y of public key here, starting with 0x04 */ };
  //                                                                |
  // Set a PIV slot 'name' (hex) containing a key <-----------------+
  key_agreement_command[3] = populated_slot;
    
  // Demo P256 public key to perform a ECDH key exchange with.
  // Base64 encoded, compressed, public key is: ArOpM6T9PaH7Hu2Lz7rCeuc4ZqBDNazjcUYegkotqvIF
  // Decompressed and hex encoded with :
  // { printf '3039301306072a8648ce3d020106082a8648ce3d030107032200'; echo -n "ArOpM6T9PaH7Hu2Lz7rCeuc4ZqBDNazjcUYegkotqvIF" | base64 -d | xxd -p -c 256; } | xxd -r -p | openssl pkey -inform DER -pubin -ec_conv_form uncompressed -outform DER | tail -c 65 | xxd -i
  uint8_t PUBLIC_KEY[65] = { 0x04, 0xb3, 0xa9, 0x33, 0xa4, 0xfd, 0x3d, 0xa1, 0xfb, 0x1e, 0xed, 0x8b, 0xcf, 0xba, 0xc2, 0x7a, 0xe7, 0x38, 0x66, 0xa0, 0x43, 0x35, 0xac, 0xe3, 0x71, 0x46, 0x1e, 0x82, 0x4a, 0x2d, 0xaa, 0xf2, 0x05, 0x8c, 0x73, 0x9f, 0xd3, 0xd6, 0x82, 0xb7, 0x6c, 0x96, 0xfb, 0xce, 0x51, 0x0a, 0x19, 0xf2, 0xdf, 0xdb, 0x3c, 0x0b, 0x11, 0xe6, 0x5d, 0x5d, 0x51, 0x7c, 0x8a, 0xc4, 0x8b, 0xe8, 0x26, 0x15, 0xd4 };
  memcpy(&key_agreement_command[11], PUBLIC_KEY, sizeof(PUBLIC_KEY));
  tuh_ccid_request_xfr_block(0, 0, 0, CCID_MSG_XFER_SHORT_APDU_LEVEL, key_agreement_command, sizeof(key_agreement_command));
  wait_card(0, 0);

  if (apdu_response_sw[0] == 0x90 && apdu_response_sw[1] == 0x00) {
    console_println("------------------------------------------------------------");
    console_printf("Hex dump of the shared secret (size=%lu bytes): ", apdu_buffer_size);
    for (size_t i = 0; i < apdu_buffer_size; i++) {
      console_printf("%02x", apdu_buffer[i]);
    }
    console_println("");
    console_println("------------------------------------------------------------");
  }
  wait_ms(50);

  console_println("Done. Bye.");

  wait_ms(1000);
  return;
}

int main() {
  board_init();
  
  // init device and host stack on configured roothub port
  tusb_rhport_init_t dev_init = {
    .role = TUSB_ROLE_DEVICE,
    .speed = TUSB_SPEED_AUTO
  };
  tusb_init(BOARD_TUD_RHPORT, &dev_init);
  board_init_after_tusb();
  
  // init host stack on configured roothub port
  tusb_rhport_init_t host_init = {
    .role = TUSB_ROLE_HOST,
    .speed = TUSB_SPEED_AUTO
  };
  tusb_init(BOARD_TUH_RHPORT, &host_init);
  board_init_after_tusb();
  
  /** Wait host and device are attached. */
  while(!(tud_cdc_connected() && tuh_ccid_get_num_interfaces() > 0))
    main_tasks();

  wait_ms(250);
  ccid_demo();
}
