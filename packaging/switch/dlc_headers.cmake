# Build an overlay for the two NX targets. SDK header decoding, license
# handling, directory enumeration and failure behavior stay in the SDK.
get_target_property(nx_system rexruntime SOURCE_DIR)
set(nx_content "${nx_system}/xam/content_manager.cpp")
file(READ "${nx_content}" nx_source)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${nx_content}")
set(nx_read [=[  auto header_file_path = ResolvePackageHeaderPath(file_name, xuid, title_id, content_type);]=])
set(nx_write [=[      ResolvePackageHeaderPath(data.file_name(), used_xuid, data.title_id, data.content_type);]=])
string(FIND "${nx_source}" "${nx_read}" nx_start)
string(FIND "${nx_source}" "${nx_write}" nx_writer)
if(nx_start LESS 0 OR nx_writer LESS 0)
    message(FATAL_ERROR "Review TU3 package metadata accesses against this SDK")
endif()
string(SUBSTRING "${nx_source}" ${nx_start} -1 nx_suffix)
string(FIND "${nx_suffix}" "\n}" nx_stop)
string(SUBSTRING "${nx_suffix}" 0 ${nx_stop} nx_original)
string(REPLACE "${nx_read}" "" nx_body "${nx_original}")
if(NOT nx_body MATCHES "return X_ERROR_SUCCESS;" OR NOT nx_body MATCHES "sizeof\\(XCONTENT_AGGREGATE_DATA\\)")
    message(FATAL_ERROR "Review the SDK package header layout")
endif()
set(nx_after [=[
  };
  if (!ng2::nx::DlcHeaders::common(xuid, title_id, uint32_t(content_type))) return readHeader();
  bool hit;
  const bool trace = ng2::nx::missionReads().trace;
  using Clock = std::chrono::steady_clock;
  const auto start = trace ? Clock::now() : Clock::time_point{};
  const auto result = nxHeaders.read(header_file_path, data, readHeader, hit);
  if (trace) {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    REXSYS_INFO("NG2 NX dlc header hit={} ns={}", hit, ns);
  }
  return result;]=])
string(REPLACE "${nx_original}" "${nx_read}\n  auto readHeader = [&]() -> X_RESULT {${nx_body}\n${nx_after}" nx_overlay "${nx_source}")
string(REPLACE "${nx_write}" "${nx_write}\n  auto guardHeader = data.content_type == XContentType::kMarketplaceContent ? nxHeaders.writing(header_path) : std::unique_lock<std::mutex>{};" nx_overlay "${nx_overlay}")
set(nx_output "${CMAKE_CURRENT_BINARY_DIR}/ng2_content_manager.cpp")
file(WRITE "${nx_output}.in" "#include \"${NG2}/packaging/switch/dlc_headers.h\"\n#include \"${NG2}/packaging/switch/mission_reads.h\"\n#include <chrono>\nstatic ng2::nx::DlcHeaders nxHeaders;\n${nx_overlay}")
configure_file("${nx_output}.in" "${nx_output}" COPYONLY)
set_source_files_properties("${nx_content}" TARGET_DIRECTORY rexruntime PROPERTIES HEADER_FILE_ONLY TRUE)
set_source_files_properties("${nx_output}" TARGET_DIRECTORY rexruntime PROPERTIES INCLUDE_DIRECTORIES "${nx_system}/xam")
target_sources(rexruntime PRIVATE "${nx_output}")
