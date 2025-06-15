#include "moderndbs/segment.h"

using FSISegment = moderndbs::FSISegment;

FSISegment::FSISegment(uint16_t segment_id, BufferManager& buffer_manager, schema::Table& table)
   : Segment(segment_id, buffer_manager), table(table) {
      free_space_inventory.resize(16);
      uint64_t max_size = buffer_manager.get_page_size() - sizeof(SlottedPage::Header);
      for (uint8_t i = 1; i < 15; i++) {
         if (i & 0b1000) {
            free_space_inventory[i] = max_size / 16 * (i + 1);
         } else {
            free_space_inventory[i] = (max_size / 2) >> (7 - i);
         }
      }
      free_space_inventory[0] = 0; 
      free_space_inventory[15] = max_size;
}

uint8_t FSISegment::encode_free_space(uint32_t free_space) {
   for (uint8_t i = 0; i < free_space_inventory.size(); i++) {
      if (free_space < free_space_inventory[i]) {
         return i - 1;
      }
   }

   return 15;
}

uint32_t FSISegment::decode_free_space(uint8_t free_space) {
   return free_space_inventory[free_space];
}

void FSISegment::update(uint64_t target_page, uint32_t free_space) {
   // target_page = segment_id | page_id
   uint64_t page_id = target_page & 0xFFFFFFull;
   uint64_t nibbles_per_page = buffer_manager.get_page_size() * 2;
   uint64_t fsi_page_id = (static_cast<uint64_t>(segment_id) << 48) ^ (page_id / nibbles_per_page);
   uint64_t fsi_page_offset = (page_id % nibbles_per_page) / 2;

   BufferFrame& fsi_page = buffer_manager.fix_page(fsi_page_id, true);

   if (page_id % 2 == 0) {
      fsi_page.get_data()[fsi_page_offset] &= 0x0F; // clear first nibble
      fsi_page.get_data()[fsi_page_offset] ^= encode_free_space(free_space) << 4; // set new value
   } else {
      fsi_page.get_data()[fsi_page_offset] &= 0xF0; // clear second nibble
      fsi_page.get_data()[fsi_page_offset] ^= encode_free_space(free_space); // set new value
   }

   buffer_manager.unfix_page(fsi_page, true);
}

std::optional<uint64_t> FSISegment::find(uint32_t required_space) {
   uint64_t slotted_page_id = 0;
   uint64_t nibbles_per_page = buffer_manager.get_page_size() * 2;

   while (slotted_page_id < table.allocated_pages) {
      uint64_t fsi_page_id = (static_cast<uint64_t>(segment_id) << 48) ^ (slotted_page_id / nibbles_per_page);
      uint64_t fsi_page_offset = (slotted_page_id % nibbles_per_page) / 2;

      BufferFrame& fsi_page = buffer_manager.fix_page(fsi_page_id, false);
      
      uint8_t free_space_nibble = fsi_page.get_data()[fsi_page_offset];
      if (slotted_page_id % 2 == 0) {
         free_space_nibble >>= 4;
      } else {
         free_space_nibble &= 0x0F;
      }

      if (decode_free_space(free_space_nibble) >= required_space) {
         buffer_manager.unfix_page(fsi_page, false);
         return slotted_page_id;
      }

      buffer_manager.unfix_page(fsi_page, false);

      slotted_page_id++;
   }

   return std::nullopt;
}
