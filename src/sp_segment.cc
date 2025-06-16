#include "moderndbs/segment.h"
#include "moderndbs/slotted_page.h"

using moderndbs::SPSegment;
using moderndbs::Segment;
using moderndbs::TID;

SPSegment::SPSegment(uint16_t segment_id, BufferManager& buffer_manager, SchemaSegment& schema, FSISegment& fsi, schema::Table& table)
   : Segment(segment_id, buffer_manager), schema(schema), fsi(fsi), table(table) {
}

TID SPSegment::allocate(uint32_t size) {
   std::optional<uint64_t> segment_page_id = fsi.find(size + sizeof(SlottedPage::Slot));
   if (!segment_page_id.has_value()) {
      uint64_t new_page_id = (static_cast<uint64_t>(segment_id) << 48) ^ table.allocated_pages++;
      BufferFrame& frame = buffer_manager.fix_page(new_page_id, true);

      SlottedPage* page = new (frame.get_data()) SlottedPage(buffer_manager.get_page_size());

      uint16_t slot_id = page->allocate(size, buffer_manager.get_page_size());

      fsi.update(new_page_id, page->get_free_space());

      buffer_manager.unfix_page(frame, true);

      return TID(new_page_id, slot_id);
   }

   uint64_t page_id = (static_cast<uint64_t>(segment_id) << 48) ^ segment_page_id.value();
   BufferFrame& frame = buffer_manager.fix_page(page_id, true);

   SlottedPage* page = reinterpret_cast<SlottedPage*>(frame.get_data());

   uint16_t slot_id = page->allocate(size, buffer_manager.get_page_size());

   fsi.update(page_id, page->get_free_space());

   buffer_manager.unfix_page(frame, true);

   return TID(page_id, slot_id);
}

uint32_t SPSegment::read(TID tid, std::byte* record, uint32_t capacity) const {
   uint64_t page_id = tid.get_page_id(segment_id);
   BufferFrame& frame = buffer_manager.fix_page(page_id, false);

   SlottedPage* page = reinterpret_cast<SlottedPage*>(frame.get_data());

   if (page->get_slots()[tid.get_slot()].is_empty()) {
      buffer_manager.unfix_page(frame, false);
      return 0;
   }

   if (page->get_slots()[tid.get_slot()].is_redirect()) {
      TID redirect_tid = page->get_slots()[tid.get_slot()].as_redirect_tid();
      buffer_manager.unfix_page(frame, false);
      return read(redirect_tid, record, capacity);
   }

   uint32_t offset_read = page->get_slots()[tid.get_slot()].get_offset();
   uint32_t size_read = page->get_slots()[tid.get_slot()].get_size();

   if (page->get_slots()[tid.get_slot()].is_redirect_target()) {
      offset_read += sizeof(TID);
      size_read -= sizeof(TID);
   }

   if (size_read > capacity) {
      size_read = capacity;
   }

   std::memcpy(record, page->get_data() + offset_read, size_read);

   buffer_manager.unfix_page(frame, false);

   return size_read;
}

uint32_t SPSegment::write(TID tid, std::byte* record, uint32_t record_size) {
   uint64_t page_id = tid.get_page_id(segment_id);
   BufferFrame& frame = buffer_manager.fix_page(page_id, true);

   SlottedPage* page = reinterpret_cast<SlottedPage*>(frame.get_data());

   if (page->get_slots()[tid.get_slot()].is_empty()) {
      buffer_manager.unfix_page(frame, true);
      return 0;
   }

   if (page->get_slots()[tid.get_slot()].is_redirect()) {
      TID redirect_tid = page->get_slots()[tid.get_slot()].as_redirect_tid();
      buffer_manager.unfix_page(frame, true);
      return write(redirect_tid, record, record_size);
   }

   uint32_t offset_write = page->get_slots()[tid.get_slot()].get_offset();
   uint32_t size_write = page->get_slots()[tid.get_slot()].get_size();

   if (page->get_slots()[tid.get_slot()].is_redirect_target()) {
      offset_write += sizeof(TID);
      size_write -= sizeof(TID);
   }

   if (size_write > record_size) {
      size_write = record_size;
   }

   std::memcpy(page->get_data() + offset_write, record, size_write);

   buffer_manager.unfix_page(frame, true);

   return size_write;
}

std::optional<TID> SPSegment::resize_helper(TID tid, uint32_t new_length) {
   uint64_t page_id = tid.get_page_id(segment_id);
   BufferFrame& frame = buffer_manager.fix_page(page_id, true);

   SlottedPage* page = reinterpret_cast<SlottedPage*>(frame.get_data());

   if (page->get_slots()[tid.get_slot()].is_redirect()) {
      TID redirected_tid = page->get_slots()[tid.get_slot()].as_redirect_tid();
      buffer_manager.unfix_page(frame, true);

      std::optional<TID> new_tid = resize_helper(redirected_tid, new_length);

      if (new_tid.has_value()) {
         frame = buffer_manager.fix_page(tid.get_page_id(segment_id), true);
         page = reinterpret_cast<SlottedPage*>(frame.get_data());
         page->get_slots()[tid.get_slot()].set_redirect_tid(new_tid.value());
         buffer_manager.unfix_page(frame, true);

         erase(redirected_tid);
      }

      return std::nullopt;
   }

   uint32_t old_space = page->get_slots()[tid.get_slot()].get_size();

   bool is_middle_page = page->get_slots()[tid.get_slot()].is_redirect_target();

   if (is_middle_page) {
      new_length += sizeof(TID);
   }

   if (new_length < old_space || new_length - old_space <= page->get_free_space()) {
      page->relocate(tid.get_slot(), new_length, buffer_manager.get_page_size());
      fsi.update(page_id, page->get_free_space());
      buffer_manager.unfix_page(frame, true);
      return std::nullopt;
   }

   if (!is_middle_page) {
      new_length += sizeof(TID);
   }

   TID new_tid = allocate(new_length);

   std::byte* back_up_record = new std::byte[old_space];
   std::memcpy(back_up_record, page->get_data() + page->get_slots()[tid.get_slot()].get_offset(), old_space);
   buffer_manager.unfix_page(frame, true);

   BufferFrame& new_page_frame = buffer_manager.fix_page(new_tid.get_page_id(segment_id), true);
   SlottedPage* new_page = reinterpret_cast<SlottedPage*>(new_page_frame.get_data());

   SlottedPage::Slot new_slot = new_page->get_slots()[new_tid.get_slot()];
   uint32_t new_offset = new_slot.get_offset();
   if (!is_middle_page) {
      std::memcpy(
         new_page->get_data() + new_offset,
         &tid,
         sizeof(TID));
      std::memcpy(
         new_page->get_data() + new_offset + sizeof(TID),
         back_up_record,
         std::min(new_length - (uint32_t) sizeof(TID), old_space));
   } else {
      std::memcpy(
         new_page->get_data() + new_page->get_slots()[new_tid.get_slot()].get_offset(), back_up_record,
         std::min(new_length, old_space));
   }

   delete[] back_up_record;

   new_page->get_slots()[new_tid.get_slot()].set_slot(
      new_page->get_slots()[new_tid.get_slot()].get_offset(),
      new_length,
      true);

   buffer_manager.unfix_page(new_page_frame, true);

   if (is_middle_page) {
      return new_tid;
   }

   BufferFrame& new_fr = buffer_manager.fix_page(tid.get_page_id(segment_id), true);
   page = reinterpret_cast<SlottedPage*>(new_fr.get_data());
   page->header.free_space += page->get_slots()[tid.get_slot()].get_size();
   page->get_slots()[tid.get_slot()].set_redirect_tid(new_tid);
   buffer_manager.unfix_page(new_fr, true);

   return std::nullopt;
}

void SPSegment::resize(TID tid, uint32_t new_length) {
   resize_helper(tid, new_length);
}

void SPSegment::erase(TID tid) {
   uint64_t page_id = tid.get_page_id(segment_id);
   BufferFrame& frame = buffer_manager.fix_page(page_id, true);

   SlottedPage* page = reinterpret_cast<SlottedPage*>(frame.get_data());

   if (page->get_slots()[tid.get_slot()].is_empty()) {
      buffer_manager.unfix_page(frame, true);
      return;
   }

   if (page->get_slots()[tid.get_slot()].is_redirect()) {
      TID redirect_tid = page->get_slots()[tid.get_slot()].as_redirect_tid();
      page->erase(tid.get_slot());
      fsi.update(page_id, page->get_free_space());
      buffer_manager.unfix_page(frame, true);
      erase(redirect_tid);
   } else {
      page->erase(tid.get_slot());
      fsi.update(page_id, page->get_free_space());
      buffer_manager.unfix_page(frame, true);
   }
}
