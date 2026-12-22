# Resolve PROJECT_VER before ESP-IDF's project() can pick another product's tag.
set(AG_FIRMWARE_ROOT "${CMAKE_CURRENT_LIST_DIR}/..")

function(_ag_version_git output)
    execute_process(
        COMMAND "${GIT_EXECUTABLE}" ${ARGN}
        WORKING_DIRECTORY "${AG_FIRMWARE_ROOT}"
        RESULT_VARIABLE result
        OUTPUT_VARIABLE value
        ERROR_VARIABLE error
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_STRIP_TRAILING_WHITESPACE
    )
    if(NOT result EQUAL 0)
        message(FATAL_ERROR "Unable to resolve firmware version (git ${ARGN}): ${error}")
    endif()
    set(${output} "${value}" PARENT_SCOPE)
endfunction()

function(ag_resolve_firmware_version product)
    cmake_parse_arguments(VERSION "DEVELOPMENT_ONLY" "" "" ${ARGN})

    # Reserve space for "-g1234567-dirty" in the ESP-IDF app descriptor.
    set(max_version_length 31)
    set(max_release_length 16)
    set(hash_length 7)

    find_package(Git QUIET)
    if(NOT GIT_FOUND OR NOT EXISTS "${AG_FIRMWARE_ROOT}/.git")
        set(PROJECT_VER "0.0.0-unknown" PARENT_SCOPE)
        return()
    endif()

    set(base_version "0.0.0")
    set(exact_tag FALSE)
    if(NOT VERSION_DEVELOPMENT_ONLY)
        # Filter before git describe so a malformed newer tag cannot hide a release.
        set(number "(0|[1-9][0-9]*)")
        set(tag_pattern "^${product}-v(${number}[.]${number}[.]${number})$")
        _ag_version_git(tags tag --merged HEAD --list "${product}-v*")
        # Git allows semicolons in tag names. Only newlines separate tags.
        string(REPLACE ";" "\\;" tags "${tags}")
        string(REPLACE "\n" ";" tags "${tags}")
        set(matches "")
        foreach(tag IN LISTS tags)
            if(tag MATCHES "${tag_pattern}")
                string(LENGTH "${CMAKE_MATCH_1}" length)
                if(length LESS_EQUAL max_release_length)
                    list(APPEND matches --match "${tag}")
                endif()
            endif()
        endforeach()

        if(matches)
            _ag_version_git(description describe --tags --long ${matches})
            if(NOT description MATCHES "^${product}-v([0-9.]+)-([0-9]+)-g[0-9a-f]+$")
                message(FATAL_ERROR "Unexpected ${product} git description: ${description}")
            endif()
            set(base_version "${CMAKE_MATCH_1}")
            if(CMAKE_MATCH_2 STREQUAL "0")
                set(exact_tag TRUE)
            endif()
        endif()
    endif()

    _ag_version_git(changes status --porcelain --untracked-files=normal)
    set(version "${base_version}")
    if(NOT exact_tag OR changes)
        _ag_version_git(head rev-parse HEAD)
        string(SUBSTRING "${head}" 0 ${hash_length} hash)
        string(APPEND version "-g${hash}")
        if(changes)
            string(APPEND version "-dirty")
        endif()
    endif()

    string(LENGTH "${version}" length)
    if(length GREATER max_version_length)
        message(FATAL_ERROR "${product} firmware version exceeds ${max_version_length} characters: ${version}")
    endif()
    message(STATUS "Resolved ${product} firmware version: ${version}")
    set(PROJECT_VER "${version}" PARENT_SCOPE)
endfunction()
