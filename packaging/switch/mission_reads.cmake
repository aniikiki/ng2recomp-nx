# Only overlay the host path reader in the two NX targets. Keep its access
# check, device selection, VFS notifications and the SDK's other caches.
get_target_property(fs_root rexfilesystem SOURCE_DIR)
set(fs_file "${fs_root}/devices/host_path_file.cpp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${fs_file}")
file(READ "${fs_file}" fs_text)
set(check_read [=[  if (!(file_access_ & (FileAccess::kGenericRead | FileAccess::kFileReadData))) {
    return X_STATUS_ACCESS_DENIED;
  }]=])
set(cache_read [=[
  if ((ng2::nx::MissionReads::candidate(byte_offset, buffer.size()) ||
       ng2::nx::ArchiveReads::eligible(buffer.size())) && file_handle_ && entry() &&
      !(file_access_ & (FileAccess::kGenericWrite | FileAccess::kFileWriteData |
                        FileAccess::kFileAppendData | FileAccess::kGenericAll))) {
    auto& ranges = ng2::nx::missionReads();
    const auto& path = static_cast<HostPathEntry*>(entry())->host_path();
    if (ng2::nx::ArchiveReads::eligible(buffer.size()) && ranges.archives.running) {
      unsigned prefix = 0;
      if (auto request = ranges.archives.take(ng2::nx::MissionReads::Range::normalized(path),
                                               byte_offset, buffer.size(), prefix)) {
#ifdef __SWITCH__
        if (entry()->is_read_only()) {
          std::memcpy(buffer.data(), request->data.get(), prefix);
          size_t tail = 0;
          if (prefix == buffer.size() ||
              (file_handle_->Read(byte_offset + prefix, buffer.data() + prefix,
                                  buffer.size() - prefix, &tail) && tail + prefix == buffer.size())) {
            *out_bytes_read = buffer.size();
            if (ranges.trace) REXLOG_INFO("NG2 NX archive hit offset={} bytes={} ready={}",
                                          byte_offset, buffer.size(), prefix);
            return X_STATUS_SUCCESS;
          }
        }
#else
        // On the writable hosted mount compare every published byte
        // with an independent file read. Never substitute mismatched data.
        if (file_handle_->Read(byte_offset, buffer.data(), buffer.size(), out_bytes_read)) {
          if (*out_bytes_read < prefix || std::memcmp(buffer.data(), request->data.get(), prefix)) {
            REXLOG_ERROR("NG2 NX archive mismatch offset={} bytes={}", byte_offset, prefix);
          } else if (ranges.trace) {
            REXLOG_INFO("NG2 NX archive verified offset={} bytes={} ready={}", byte_offset, buffer.size(), prefix);
          }
          return X_STATUS_SUCCESS;
        }
        return X_STATUS_END_OF_FILE;
#endif
      }
    }
    auto chapter = ranges.takeChapter(path, byte_offset, buffer.size());
    if (const auto* src = chapter ? chapter.get() : ranges.lookup(path, byte_offset, buffer.size())) {
#ifdef __SWITCH__
      if (entry()->is_read_only()) {
        std::memcpy(buffer.data(), src, buffer.size());
        *out_bytes_read = buffer.size();
        if (ranges.trace) REXLOG_INFO("NG2 NX resident read offset={} bytes={}", byte_offset, buffer.size());
        return X_STATUS_SUCCESS;
      }
#else
      // Linux mounts marketplace content writable. Retain the live read
      // and compare its result with the snapshot for every matched range.
      if (file_handle_->Read(byte_offset, buffer.data(), buffer.size(), out_bytes_read)) {
        if (*out_bytes_read == buffer.size() && !std::memcmp(buffer.data(), src, buffer.size())) {
          std::memcpy(buffer.data(), src, buffer.size());
          if (ranges.trace) REXLOG_INFO("NG2 NX resident verified offset={} bytes={}", byte_offset, buffer.size());
        } else if (ranges.trace) {
          REXLOG_ERROR("NG2 NX resident mismatch offset={} bytes={}", byte_offset, buffer.size());
        }
        return X_STATUS_SUCCESS;
      }
      return X_STATUS_END_OF_FILE;
#endif
    }
  }
]=])
string(REPLACE "${check_read}" "${check_read}\n${cache_read}" fs_overlay "${fs_text}")
if(fs_overlay STREQUAL fs_text)
    message(FATAL_ERROR "Review the HostPathFile read guard against this SDK")
endif()
set(fs_output "${CMAKE_CURRENT_BINARY_DIR}/ng2_host_path_file.cpp")
file(WRITE "${fs_output}.in" "#include \"${NG2}/packaging/switch/mission_reads.h\"\n#include <rex/logging.h>\nnamespace ng2::nx { MissionReads& missionReads() { static MissionReads ranges; return ranges; } }\n${fs_overlay}")
configure_file("${fs_output}.in" "${fs_output}" COPYONLY)
set_source_files_properties("${fs_file}" TARGET_DIRECTORY rexfilesystem PROPERTIES HEADER_FILE_ONLY TRUE)
set_source_files_properties("${fs_output}" TARGET_DIRECTORY rexfilesystem PROPERTIES INCLUDE_DIRECTORIES "${fs_root}/devices")
target_sources(rexfilesystem PRIVATE "${fs_output}")
