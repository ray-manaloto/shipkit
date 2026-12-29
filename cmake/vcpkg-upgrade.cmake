cmake_minimum_required(VERSION 3.31)

# Live `[deps.<name>.upgrade]` provider for mise protocol v1 (shipkit).
# Supports `vcpkg-baseline` (builtin-baseline / default-registry) and `vcpkg-ut` (ports/ut).
# Fails closed with a named reason on any lookup, history, or archive error.

execute_process(COMMAND "${CMAKE_COMMAND}" -E cat - OUTPUT_VARIABLE req COMMAND_ERROR_IS_FATAL ANY)

string(JSON proto_version GET "${req}" version)
string(JSON change_count LENGTH "${req}" changes)
string(JSON provider GET "${req}" provider)
if(NOT proto_version EQUAL 1 OR NOT CMAKE_ARGV3 MATCHES "^(plan|apply)$")
  message(FATAL_ERROR "unexpected protocol version or mode")
endif()

if(DEFINED ENV{TMPDIR} AND NOT "$ENV{TMPDIR}" STREQUAL "")
  set(tmp_base "$ENV{TMPDIR}")
else()
  set(tmp_base "/tmp")
endif()
string(RANDOM LENGTH 12 ALPHABET "0123456789abcdef" tmp_id)
set(tmp_dir "${tmp_base}/shipkit-vcpkg-upgrade-${tmp_id}")
file(MAKE_DIRECTORY "${tmp_dir}")

function(die msg)
  file(REMOVE_RECURSE "${tmp_dir}")
  message(FATAL_ERROR "${msg}")
endfunction()

function(env_or var default out_var)
  if(DEFINED ENV{${var}} AND NOT "$ENV{${var}}" STREQUAL "")
    set(${out_var} "$ENV{${var}}" PARENT_SCOPE)
  else()
    set(${out_var} "${default}" PARENT_SCOPE)
  endif()
endfunction()

env_or(VCPKG_UPGRADE_VCPKG_URL "https://github.com/microsoft/vcpkg" vcpkg_url)
env_or(VCPKG_UPGRADE_API_URL "https://api.github.com" api_url)
env_or(VCPKG_UPGRADE_RAW_URL "https://raw.githubusercontent.com" raw_url)
env_or(VCPKG_UPGRADE_ARCHIVE_URL "https://github.com" archive_url)
env_or(MISE_DEPS_ROOT "${CMAKE_CURRENT_SOURCE_DIR}" deps_root)

function(checked_hex value width label)
  string(LENGTH "${value}" n)
  if(NOT n EQUAL width OR NOT value MATCHES "^[0-9a-f]+$")
    die("malformed ${label} digest")
  endif()
endfunction()

function(checked_url url allow_file label)
  if(url MATCHES "^[a-zA-Z]+://[^/?#]*@")
    die("URL with embedded credentials rejected for ${label}")
  endif()
  if(url MATCHES "^https://")
    return()
  endif()
  if(url MATCHES "^http://(127\\.0\\.0\\.1|localhost)(:[0-9]+)?/")
    return()
  endif()
  if(allow_file AND url MATCHES "^file://")
    return()
  endif()
  die("unsupported URL scheme for ${label}")
endfunction()

function(checked_timestamp ts label)
  if(
    NOT
      ts
        MATCHES
        "^[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]T[0-9][0-9]:[0-9][0-9]:[0-9][0-9](\\.[0-9]+)?Z$"
  )
    die("malformed ${label} timestamp: ${ts}")
  endif()
endfunction()

set(cutoff "")
string(JSON cutoff_type ERROR_VARIABLE err_ct TYPE "${req}" cutoff)
if(NOT err_ct AND cutoff_type STREQUAL "STRING")
  string(JSON cutoff GET "${req}" cutoff)
  checked_timestamp("${cutoff}" "cutoff")
  string(SUBSTRING "${cutoff}" 0 19 cutoff)
  set(cutoff "${cutoff}Z")
elseif(NOT err_ct AND NOT cutoff_type STREQUAL "NULL")
  die("malformed cutoff field in request")
endif()

function(download_file url dest label is_api)
  checked_url("${url}" FALSE "${label}")
  set(headers HTTPHEADER "User-Agent: shipkit-vcpkg-upgrade")
  if(is_api)
    list(APPEND headers HTTPHEADER "Accept: application/vnd.github+json")
    if(
      url MATCHES "^https://api\\.github\\.com/"
      AND DEFINED ENV{DEPS_UPGRADE_READ_TOKEN}
      AND NOT "$ENV{DEPS_UPGRADE_READ_TOKEN}" STREQUAL ""
    )
      list(APPEND headers HTTPHEADER "Authorization: Bearer $ENV{DEPS_UPGRADE_READ_TOKEN}")
    endif()
  endif()
  file(
    DOWNLOAD "${url}"
    "${dest}"
    TLS_VERIFY ON
    TIMEOUT 30
    INACTIVITY_TIMEOUT 30
    ${headers}
    STATUS dl_status
  )
  list(GET dl_status 0 dl_code)
  if(NOT dl_code EQUAL 0)
    die("${label} lookup failed (curl code ${dl_code})")
  endif()
endfunction()

function(fetch_json url label is_api out_var)
  set(dest "${tmp_dir}/response.json")
  download_file("${url}" "${dest}" "${label}" "${is_api}")
  file(READ "${dest}" body)
  file(REMOVE "${dest}")
  set(${out_var} "${body}" PARENT_SCOPE)
endfunction()

function(verify_fast_forward repo_path old_sha new_sha label)
  set(allow_behind FALSE)
  if(ARGC GREATER 4)
    set(allow_behind "${ARGV4}")
  endif()
  set(ff_is_behind FALSE PARENT_SCOPE)
  fetch_json(
    "${api_url}/repos/${repo_path}/compare/${old_sha}...${new_sha}"
    "${label} compare"
    TRUE
    cmp_json
  )
  string(JSON cmp_status ERROR_VARIABLE err_s GET "${cmp_json}" status)
  string(JSON behind_by ERROR_VARIABLE err_b GET "${cmp_json}" behind_by)
  string(JSON merge_base ERROR_VARIABLE err_m GET "${cmp_json}" merge_base_commit sha)
  if(err_s OR err_b OR err_m)
    die("${label} compare returned incomplete JSON")
  endif()
  if(
    allow_behind
    AND cmp_status STREQUAL "behind"
    AND behind_by GREATER 0
    AND merge_base STREQUAL new_sha
  )
    set(ff_is_behind TRUE PARENT_SCOPE)
    return()
  endif()
  if(NOT cmp_status STREQUAL "ahead" OR NOT behind_by EQUAL 0 OR NOT merge_base STREQUAL old_sha)
    die(
      "${label} history is not fast-forward (status=${cmp_status}, behind_by=${behind_by}, merge_base=${merge_base})"
    )
  endif()
endfunction()

function(
  replace_unique
  content
  old_text
  new_text
  label
  out_var
)
  string(FIND "${content}" "${old_text}" first_pos)
  string(FIND "${content}" "${old_text}" last_pos REVERSE)
  if(first_pos LESS 0 OR NOT first_pos EQUAL last_pos)
    die("ambiguous or missing pin in ${label}")
  endif()
  string(REPLACE "${old_text}" "${new_text}" updated "${content}")
  set(${out_var} "${updated}" PARENT_SCOPE)
endfunction()

function(is_overlay_port dep_name cfg_json out_var)
  set(found FALSE)
  string(JSON overlays_len ERROR_VARIABLE no_overlays LENGTH "${cfg_json}" overlay-ports)
  if(NOT no_overlays AND overlays_len GREATER 0)
    math(EXPR last_idx "${overlays_len} - 1")
    foreach(idx RANGE 0 ${last_idx})
      string(JSON rel_dir GET "${cfg_json}" overlay-ports ${idx})
      cmake_path(
        ABSOLUTE_PATH rel_dir
        BASE_DIRECTORY "${deps_root}"
        NORMALIZE
        OUTPUT_VARIABLE abs_dir
      )
      if(EXISTS "${abs_dir}/${dep_name}/vcpkg.json")
        set(found TRUE)
        break()
      endif()
    endforeach()
  endif()
  set(${out_var} "${found}" PARENT_SCOPE)
endfunction()

set(plan "[]")
set(applied 0)

macro(
  propose
  name
  path
  old_val
  new_val
  stamp
  held
)
  set(take FALSE)
  if(NOT "${old_val}" STREQUAL "${new_val}")
    string(JSON idx LENGTH "${plan}")
    string(
      JSON plan
      SET "${plan}"
      ${idx}
      "{\"name\":\"${name}\",\"path\":\"${path}\",\"from\":\"${old_val}\",\"to\":\"${new_val}\",\"published_at\":\"${stamp}\",\"breaking\":${held}}"
    )
    if(change_count GREATER 0)
      math(EXPR last_change "${change_count} - 1")
      foreach(ci RANGE 0 ${last_change})
        string(JSON item GET "${req}" changes ${ci})
        foreach(k IN ITEMS name path from to)
          string(JSON got_${k} GET "${item}" ${k})
        endforeach()
        if(
          got_name STREQUAL "${name}"
          AND got_path STREQUAL "${path}"
          AND got_from STREQUAL "${old_val}"
          AND got_to STREQUAL "${new_val}"
        )
          set(take TRUE)
          math(EXPR applied "${applied} + 1")
        endif()
      endforeach()
    endif()
  endif()
endmacro()

if(provider STREQUAL "vcpkg-baseline")
  file(READ vcpkg.json manifest)
  file(READ vcpkg-configuration.json cfg)
  string(JSON reg ERROR_VARIABLE no_reg GET "${cfg}" default-registry)
  string(JSON old ERROR_VARIABLE no_old GET "${manifest}" builtin-baseline)
  if(no_reg AND NOT no_old)
    set(path "vcpkg.json")
    set(target_text "${manifest}")
  elseif(no_old AND NOT no_reg)
    set(path "vcpkg-configuration.json")
    set(target_text "${cfg}")
    string(JSON kind ERROR_VARIABLE no_kind GET "${reg}" kind)
    if(no_kind OR NOT kind STREQUAL "builtin")
      die("unexpected default-registry kind in vcpkg-configuration.json")
    endif()
    string(JSON old ERROR_VARIABLE no_reg_base GET "${reg}" baseline)
    if(no_reg_base)
      die("missing default-registry.baseline in vcpkg-configuration.json")
    endif()
  else()
    die("ambiguous or missing vcpkg baseline")
  endif()
  checked_hex("${old}" 40 "baseline")
  if(CMAKE_ARGV3 STREQUAL "apply" AND change_count GREATER 0)
    if(NOT change_count EQUAL 1)
      die("vcpkg-baseline apply expects exactly one change")
    endif()
    string(JSON req_item GET "${req}" changes 0)
    string(JSON req_name GET "${req_item}" name)
    string(JSON req_path GET "${req_item}" path)
    string(JSON req_from GET "${req_item}" from)
    string(JSON next GET "${req_item}" to)
    if(
      NOT req_name STREQUAL "microsoft-vcpkg"
      OR NOT req_path STREQUAL path
      OR NOT req_from STREQUAL old
    )
      die("candidate moved between plan and apply")
    endif()
  elseif(NOT cutoff STREQUAL "")
    fetch_json(
      "${api_url}/repos/microsoft/vcpkg/commits?until=${cutoff}&per_page=1"
      "vcpkg commits until cutoff"
      TRUE
      cutoff_commits
    )
    string(JSON cc_type ERROR_VARIABLE err_cct TYPE "${cutoff_commits}")
    if(err_cct OR NOT cc_type STREQUAL "ARRAY")
      die("vcpkg cutoff commit lookup returned unexpected JSON")
    endif()
    string(JSON cc_len LENGTH "${cutoff_commits}")
    if(cc_len EQUAL 0)
      die("no vcpkg commit found at or before cutoff")
    endif()
    string(JSON next ERROR_VARIABLE err_cnext GET "${cutoff_commits}" 0 sha)
    if(err_cnext)
      die("vcpkg cutoff commit entry missing sha")
    endif()
  else()
    checked_url("${vcpkg_url}" TRUE "vcpkg git remote")
    execute_process(
      COMMAND git ls-remote --exit-code "${vcpkg_url}" HEAD
      OUTPUT_VARIABLE ls_out
      ERROR_VARIABLE ls_err
      RESULT_VARIABLE ls_rc
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT ls_rc EQUAL 0)
      die("vcpkg ls-remote failed (exit ${ls_rc})")
    endif()
    if(NOT ls_out MATCHES "^([0-9a-f]+)\tHEAD$")
      die("vcpkg ls-remote returned unexpected output")
    endif()
    set(next "${CMAKE_MATCH_1}")
  endif()
  checked_hex("${next}" 40 "vcpkg HEAD")

  if(NOT old STREQUAL next)
    set(allow_behind FALSE)
    if(CMAKE_ARGV3 STREQUAL "plan" AND NOT cutoff STREQUAL "")
      set(allow_behind TRUE)
    endif()
    verify_fast_forward("microsoft/vcpkg" "${old}" "${next}" "vcpkg baseline" "${allow_behind}")
    if(NOT ff_is_behind)
      fetch_json(
        "${api_url}/repos/microsoft/vcpkg/commits/${next}"
        "vcpkg commit"
        TRUE
        commit_json
      )
      string(JSON commit_sha ERROR_VARIABLE err_csha GET "${commit_json}" sha)
      string(JSON stamp ERROR_VARIABLE err_cdt GET "${commit_json}" commit committer date)
      if(err_csha OR err_cdt OR NOT commit_sha STREQUAL next)
        die("vcpkg commit lookup returned unexpected JSON")
      endif()
      checked_timestamp("${stamp}" "vcpkg commit")
      if(NOT cutoff STREQUAL "")
        string(SUBSTRING "${stamp}" 0 19 stamp_norm)
        set(stamp_norm "${stamp_norm}Z")
        if(CMAKE_ARGV3 STREQUAL "apply" AND stamp_norm STRGREATER cutoff)
          die("requested baseline commit is newer than cutoff")
        endif()
      endif()

      fetch_json(
        "${raw_url}/microsoft/vcpkg/${old}/versions/baseline.json"
        "old baseline.json"
        FALSE
        old_versions
      )
      fetch_json(
        "${raw_url}/microsoft/vcpkg/${next}/versions/baseline.json"
        "new baseline.json"
        FALSE
        new_versions
      )

      set(held false)
      string(JSON deps_len ERROR_VARIABLE no_deps LENGTH "${manifest}" dependencies)
      if(NOT no_deps AND deps_len GREATER 0)
        math(EXPR last_dep "${deps_len} - 1")
        foreach(di RANGE 0 ${last_dep})
          string(JSON dep_type TYPE "${manifest}" dependencies ${di})
          if(dep_type STREQUAL "STRING")
            string(JSON dep_name GET "${manifest}" dependencies ${di})
          elseif(dep_type STREQUAL "OBJECT")
            string(JSON dep_name GET "${manifest}" dependencies ${di} name)
          else()
            die("unsupported dependency entry type in vcpkg.json")
          endif()
          is_overlay_port("${dep_name}" "${cfg}" is_overlay)
          if(is_overlay)
            continue()
          endif()
          string(
            JSON new_ver
            ERROR_VARIABLE no_new_ver
            GET "${new_versions}"
            default
            "${dep_name}"
            baseline
          )
          if(no_new_ver)
            die("required dependency '${dep_name}' missing in new baseline.json")
          endif()
          string(
            JSON old_ver
            ERROR_VARIABLE no_old_ver
            GET "${old_versions}"
            default
            "${dep_name}"
            baseline
          )
          if(no_old_ver)
            die("required dependency '${dep_name}' missing in old baseline.json")
          endif()
          if(old_ver MATCHES "^([0-9]+)")
            set(old_major "${CMAKE_MATCH_1}")
          else()
            set(old_major "")
          endif()
          if(new_ver MATCHES "^([0-9]+)")
            set(new_major "${CMAKE_MATCH_1}")
          else()
            set(new_major "")
          endif()
          if(old_major STREQUAL "" OR new_major STREQUAL "" OR NOT old_major STREQUAL new_major)
            set(held true)
          endif()
        endforeach()
      endif()

      propose("microsoft-vcpkg" "${path}" "${old}" "${next}" "${stamp}" "${held}")
      if(take)
        replace_unique("${target_text}" "${old}" "${next}" "${path}" updated_text)
        file(WRITE "${path}" "${updated_text}")
      endif()
    endif()
  endif()

elseif(provider STREQUAL "vcpkg-ut")
  set(meta_path "ports/ut/vcpkg.json")
  set(portfile_path "ports/ut/portfile.cmake")
  file(READ "${meta_path}" meta)
  file(READ "${portfile_path}" recipe)

  string(JSON port_name ERROR_VARIABLE no_name GET "${meta}" name)
  if(no_name OR NOT port_name STREQUAL "ut")
    die("unexpected port name in ${meta_path}")
  endif()
  string(JSON old_ver ERROR_VARIABLE no_ver GET "${meta}" version)
  if(no_ver OR NOT old_ver MATCHES "^([0-9]+)\\.[0-9]+\\.[0-9]+$")
    die("missing or non-semver version in ${meta_path}")
  endif()
  set(old_major "${CMAKE_MATCH_1}")
  string(JSON port_ver ERROR_VARIABLE no_pv GET "${meta}" port-version)
  if(NOT no_pv AND NOT port_ver EQUAL 0)
    die("non-zero port-version in ${meta_path} requires manual review")
  endif()

  if(NOT recipe MATCHES "REPO ([A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+)")
    die("missing REPO in ${portfile_path}")
  endif()
  set(repo "${CMAKE_MATCH_1}")
  if(NOT recipe MATCHES "REF ([0-9a-f]+)")
    die("missing REF in ${portfile_path}")
  endif()
  set(old_ref "${CMAKE_MATCH_1}")
  checked_hex("${old_ref}" 40 "ut REF")
  if(NOT recipe MATCHES "SHA512 ([0-9a-f]+)")
    die("missing SHA512 in ${portfile_path}")
  endif()
  set(old_sha512 "${CMAKE_MATCH_1}")
  checked_hex("${old_sha512}" 128 "ut SHA512")

  fetch_json(
    "${api_url}/repos/${repo}/releases?per_page=100"
    "ut releases"
    TRUE
    releases_json
  )
  string(JSON rel_type ERROR_VARIABLE err_rt TYPE "${releases_json}")
  if(err_rt OR NOT rel_type STREQUAL "ARRAY")
    die("ut releases lookup returned unexpected JSON")
  endif()
  string(JSON rel_len LENGTH "${releases_json}")
  if(rel_len EQUAL 100)
    die("ut releases response hit 100-entry page limit; pagination required")
  endif()
  set(best_same_ver "")
  set(best_same_tag "")
  set(best_same_stamp "")
  set(best_any_ver "")
  set(best_any_tag "")
  set(best_any_stamp "")
  if(rel_len GREATER 0)
    math(EXPR last_rel "${rel_len} - 1")
    foreach(ri RANGE 0 ${last_rel})
      string(JSON d_type ERROR_VARIABLE err_dt TYPE "${releases_json}" ${ri} draft)
      string(JSON p_type ERROR_VARIABLE err_pt TYPE "${releases_json}" ${ri} prerelease)
      if(err_dt OR err_pt OR NOT d_type STREQUAL "BOOLEAN" OR NOT p_type STREQUAL "BOOLEAN")
        die("ut release entry missing boolean draft/prerelease fields")
      endif()
      string(JSON is_draft GET "${releases_json}" ${ri} draft)
      string(JSON is_pre GET "${releases_json}" ${ri} prerelease)
      if(is_draft OR is_pre)
        continue()
      endif()
      string(JSON tag ERROR_VARIABLE err_t GET "${releases_json}" ${ri} tag_name)
      if(err_t OR NOT tag MATCHES "^v(([0-9]+)\\.[0-9]+\\.[0-9]+)$")
        continue()
      endif()
      set(cand_ver "${CMAKE_MATCH_1}")
      set(cand_major "${CMAKE_MATCH_2}")
      string(JSON cand_stamp ERROR_VARIABLE err_ps GET "${releases_json}" ${ri} published_at)
      if(err_ps)
        die("ut release ${tag} missing published_at")
      endif()
      checked_timestamp("${cand_stamp}" "ut release")
      string(SUBSTRING "${cand_stamp}" 0 19 cand_stamp_norm)
      set(cand_stamp_norm "${cand_stamp_norm}Z")
      if(NOT cutoff STREQUAL "" AND cand_stamp_norm STRGREATER cutoff)
        continue()
      endif()
      if(best_any_ver STREQUAL "" OR cand_ver VERSION_GREATER best_any_ver)
        set(best_any_ver "${cand_ver}")
        set(best_any_tag "${tag}")
        set(best_any_stamp "${cand_stamp}")
      endif()
      if(
        cand_major STREQUAL old_major
        AND cand_ver VERSION_GREATER old_ver
        AND (best_same_ver STREQUAL "" OR cand_ver VERSION_GREATER best_same_ver)
      )
        set(best_same_ver "${cand_ver}")
        set(best_same_tag "${tag}")
        set(best_same_stamp "${cand_stamp}")
      endif()
    endforeach()
  endif()
  set(ut_skip_behind FALSE)
  if(NOT best_same_ver STREQUAL "")
    set(next_ver "${best_same_ver}")
    set(next_tag "${best_same_tag}")
    set(stamp "${best_same_stamp}")
  elseif(NOT best_any_ver STREQUAL "")
    set(next_ver "${best_any_ver}")
    set(next_tag "${best_any_tag}")
    set(stamp "${best_any_stamp}")
  elseif(NOT cutoff STREQUAL "")
    set(ut_skip_behind TRUE)
  else()
    die("no stable semver release found for ${repo}")
  endif()

  if(NOT ut_skip_behind AND next_ver VERSION_LESS old_ver)
    if(NOT cutoff STREQUAL "")
      set(ut_skip_behind TRUE)
    else()
      die("upstream release ${next_ver} is older than pinned ${old_ver}")
    endif()
  endif()

  if(ut_skip_behind)
    set(next_ref "${old_ref}")
  else()
    checked_url("${archive_url}/${repo}.git" TRUE "ut git remote")
    execute_process(
      COMMAND
        git ls-remote --exit-code "${archive_url}/${repo}.git" "refs/tags/${next_tag}"
        "refs/tags/${next_tag}^{}"
      OUTPUT_VARIABLE tag_out
      ERROR_VARIABLE tag_err
      RESULT_VARIABLE tag_rc
      OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(NOT tag_rc EQUAL 0 OR tag_out STREQUAL "")
      die("ut tag lookup failed for ${next_tag} (exit ${tag_rc})")
    endif()
    string(REPLACE "\n" ";" tag_lines "${tag_out}")
    set(direct_sha "")
    set(peeled_sha "")
    foreach(line IN LISTS tag_lines)
      string(FIND "${line}" "\t" tab_pos)
      if(tab_pos LESS 1)
        continue()
      endif()
      string(SUBSTRING "${line}" 0 ${tab_pos} line_sha)
      math(EXPR ref_start "${tab_pos} + 1")
      string(SUBSTRING "${line}" ${ref_start} -1 line_ref)
      if(line_ref STREQUAL "refs/tags/${next_tag}^{}")
        set(peeled_sha "${line_sha}")
      elseif(line_ref STREQUAL "refs/tags/${next_tag}")
        set(direct_sha "${line_sha}")
      endif()
    endforeach()
    if(NOT peeled_sha STREQUAL "")
      set(next_ref "${peeled_sha}")
    elseif(NOT direct_sha STREQUAL "")
      set(next_ref "${direct_sha}")
    else()
      die("ut tag ${next_tag} missing in ls-remote output")
    endif()
    checked_hex("${next_ref}" 40 "ut tag commit")
  endif()

  if(ut_skip_behind)
    # Current pin is newer than cutoff; emit an empty plan.
  elseif(next_ver VERSION_EQUAL old_ver)
    if(NOT next_ref STREQUAL old_ref)
      die(
        "ut tag ${next_tag} moved (${old_ref} -> ${next_ref}); requires manual review"
      )
    endif()
  else()
    verify_fast_forward("${repo}" "${old_ref}" "${next_ref}" "ut release")
    string(REGEX MATCH "^([0-9]+)" _ "${next_ver}")
    set(next_major "${CMAKE_MATCH_1}")
    set(held false)
    if(NOT next_major STREQUAL old_major)
      set(held true)
    endif()
    propose("ut" "${meta_path}" "${old_ver}" "${next_ver}" "${stamp}" "${held}")
    if(take)
      if(NOT change_count EQUAL 1)
        die("vcpkg-ut apply expects exactly one matching change")
      endif()
      set(archive_path "${tmp_dir}/ut-${next_ref}.tar.gz")
      download_file(
        "${archive_url}/${repo}/archive/${next_ref}.tar.gz"
        "${archive_path}"
        "ut archive"
        FALSE
      )
      file(SIZE "${archive_path}" archive_size)
      if(NOT archive_size GREATER 0)
        die("downloaded ut archive is empty")
      endif()
      execute_process(
        COMMAND "${CMAKE_COMMAND}" -E tar tzf "${archive_path}"
        OUTPUT_VARIABLE tar_list
        ERROR_VARIABLE tar_err
        RESULT_VARIABLE tar_rc
      )
      if(NOT tar_rc EQUAL 0 OR NOT tar_list MATCHES "(^|\n)[^/\r\n]+/include/ut/")
        die("downloaded ut archive is invalid or missing include/ut/")
      endif()
      file(SHA512 "${archive_path}" next_sha512)
      file(REMOVE "${archive_path}")
      checked_hex("${next_sha512}" 128 "ut downloaded SHA512")
      # Validate all three unique replacements in memory before writing either file.
      replace_unique(
        "${recipe}"
        "REF ${old_ref}"
        "REF ${next_ref}"
        "${portfile_path}"
        new_recipe
      )
      replace_unique(
        "${new_recipe}"
        "SHA512 ${old_sha512}"
        "SHA512 ${next_sha512}"
        "${portfile_path}"
        new_recipe
      )
      replace_unique(
        "${meta}"
        "\"version\": \"${old_ver}\""
        "\"version\": \"${next_ver}\""
        "${meta_path}"
        new_meta
      )
      file(WRITE "${portfile_path}" "${new_recipe}")
      file(WRITE "${meta_path}" "${new_meta}")
    endif()
  endif()

else()
  die("unsupported provider: ${provider}")
endif()

file(REMOVE_RECURSE "${tmp_dir}")

if(CMAKE_ARGV3 STREQUAL "plan")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "${plan}" COMMAND_ERROR_IS_FATAL ANY)
elseif(NOT applied EQUAL change_count)
  message(FATAL_ERROR "candidate moved between plan and apply")
endif()
