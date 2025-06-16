#include "moderndbs/slotted_page.h"
#include <cstring>
#include <algorithm>
#include <vector>

using moderndbs::SlottedPage;

SlottedPage::Header::Header(uint32_t page_size)
   : slot_count(0),
     first_free_slot(0),
     data_start(page_size),
     free_space(page_size - sizeof(Header)) {}

SlottedPage::SlottedPage(uint32_t page_size)
   : header(page_size) {
   std::memset(get_data() + sizeof(SlottedPage), 0x00, page_size - sizeof(SlottedPage));
}

std::byte *SlottedPage::get_data() {
   return reinterpret_cast<std::byte*>(this);
}

const std::byte *SlottedPage::get_data() const {
   return reinterpret_cast<const std::byte*>(this);
}

SlottedPage::Slot *SlottedPage::get_slots() {
   return reinterpret_cast<SlottedPage::Slot*>(get_data() + sizeof(SlottedPage));
}

const SlottedPage::Slot *SlottedPage::get_slots() const {
   return reinterpret_cast<const SlottedPage::Slot*>(get_data() + sizeof(SlottedPage));
}

uint32_t SlottedPage::get_fragmented_free_space() {
   uint32_t header_slots_size = sizeof(SlottedPage::Header) + sizeof(SlottedPage::Slot) * header.slot_count;
   return header.data_start - header_slots_size;
}

uint16_t SlottedPage::allocate(uint32_t data_size, uint32_t page_size) {
   uint32_t required_size = data_size;

   uint16_t slot_id = header.first_free_slot;
   if (slot_id == header.slot_count) {
      header.slot_count++;
      header.first_free_slot++;
      required_size += sizeof(SlottedPage::Slot);
   } else {
      for (uint16_t i = slot_id + 1; i < header.slot_count; ++i) {
         if (get_slots()[i].is_empty()) {
            header.first_free_slot = i;
            break;
         }
      }

      if (slot_id == header.first_free_slot) {
         header.first_free_slot = header.slot_count;
      }
   }
   header.free_space -= required_size;

   if (get_fragmented_free_space() < required_size) {
      compactify(page_size);
   }

   header.data_start -= data_size;
   get_slots()[slot_id].set_slot(header.data_start, data_size, false);
   return slot_id;
}

void SlottedPage::relocate(uint16_t slot_id, uint32_t data_size, uint32_t page_size) {
   bool _is_redirect_target = get_slots()[slot_id].is_redirect_target();
   uint32_t old_data_size = get_slots()[slot_id].get_size();

   if (data_size == old_data_size) {
      return;
   }

   std::vector<char> backup_buffer(old_data_size);
   std::memcpy(backup_buffer.data(), get_data() + get_slots()[slot_id].get_offset(), old_data_size);

   erase(slot_id);
   
   uint16_t temp = allocate(data_size, page_size);
   get_slots()[slot_id].set_slot(
      get_slots()[temp].get_offset(),
      data_size,
      _is_redirect_target
   );

   if (temp != slot_id) {
      if (slot_id >= header.slot_count) {
         header.slot_count = slot_id + 1;
      }
      get_slots()[temp].clear();
      if (temp < header.first_free_slot) {
         header.first_free_slot = temp;
      }
      while (get_slots()[header.slot_count - 1].is_empty() && header.slot_count > 0) {
         header.slot_count--;
         header.free_space += sizeof(SlottedPage::Slot);
      }
   }

   std::memcpy(get_data() + header.data_start, backup_buffer.data(), std::min(old_data_size, data_size));
}

void SlottedPage::erase(uint16_t slot_id) {
   header.free_space += get_slots()[slot_id].get_size();
   if (get_slots()[slot_id].get_offset() == header.data_start) {
      header.data_start += get_slots()[slot_id].get_size();
   }
   get_slots()[slot_id].clear();

   if (slot_id < header.first_free_slot) {
      header.first_free_slot = slot_id;
   }

   while (get_slots()[header.slot_count - 1].is_empty() && header.slot_count > 0) {
      header.slot_count--;
      header.free_space += sizeof(SlottedPage::Slot);
   }
}

void SlottedPage::compactify(uint32_t page_size) {
   std::vector<SlottedPage::Slot*> slots_with_data;
   for (uint16_t i = 0; i < header.slot_count; i++) {
      if (get_slots()[i].is_empty() || get_slots()[i].is_redirect()) continue;
      slots_with_data.emplace_back(get_slots() + i);
   }

   std::sort(
      slots_with_data.begin(), 
      slots_with_data.end(), 
      [](const SlottedPage::Slot *a, const SlottedPage::Slot *b) {
         return a->get_offset() > b->get_offset();
      }
   );

   uint32_t compacted_offset = page_size;
   for (SlottedPage::Slot *slot : slots_with_data) {
      uint32_t new_offset = compacted_offset - slot->get_size();
      std::memmove(get_data() + new_offset, get_data() + slot->get_offset(), slot->get_size());
      slot->set_slot(new_offset, slot->get_size(), slot->is_redirect_target());
      compacted_offset = new_offset;
   }

   header.data_start = compacted_offset;
}
