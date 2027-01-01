# Instrument the build copy only. Keep the original partitions for the
# fingerprint checks on the TU3 native replacements.
set(card_dir "${CMAKE_CURRENT_BINARY_DIR}/guest-cards")
file(MAKE_DIRECTORY "${card_dir}")
set(card_sources)
foreach(source IN LISTS GENERATED_SOURCES)
    get_filename_component(part "${source}" NAME)
    if(part MATCHES "^ng2_recomp[.][0-9]+[.]cpp$")
        set(copy "${card_dir}/${part}")
        add_custom_command(OUTPUT "${copy}"
            COMMAND python3 -B "${CMAKE_CURRENT_LIST_DIR}/ppc_cards.py" "${source}" "${copy}"
            DEPENDS "${CMAKE_CURRENT_LIST_DIR}/ppc_cards.py" "${source}" VERBATIM)
        list(APPEND card_sources "${copy}")
    else()
        list(APPEND card_sources "${source}")
    endif()
endforeach()
set(GENERATED_SOURCES ${card_sources})
