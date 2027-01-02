#pragma once

void print_ccid_desc(const ccidh_reader_descriptor_t* desc_sc);
void print_key_metadata(const uint8_t* apdu_response);
void print_ccid_card_status(const uint8_t slotIndex, const ccid_slot_status_t* status);
void print_ccid_slot_parameters(const uint8_t slotIndex, const ccid_slot_parameters_t* parameters);