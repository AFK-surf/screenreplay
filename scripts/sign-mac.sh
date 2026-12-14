#!/bin/bash
# Signs ScreenReplay.app (what build-mac.sh made: its nested ScreenReplay Helper.app, ScreenReplayViewer, the menu bar
# host) with AFK AI's Developer ID ("Developer ID Application: AFK AI, Inc. (D9AAN3VJK8)", hardened runtime, secure
# timestamp; the helper with mac/Entitlements/Helper.entitlements, the microphone), has Apple notarize it, staples the
# ticket and makes ScreenReplay-mac.zip again next to it: what Gatekeeper opens as downloaded and Updater.swift takes as
# a release. The identity and the notarytool profile (AFK-Developer-ID-Keychain) are in AFK's signing keychain: in CI
# its base64 in two halves, MACOS_DEVELOPER_ID_KEYCHAIN_B64_1 and _2 (a secret holds 48 KB at most), opened with
# KEYCHAIN_PASSWORD_AFK, the same three secrets AFK-surf/monoid signs still.fail with.
#   scripts/sign-mac.sh out/mac/ScreenReplay.app            all of it, by hand
# CI (macos.yml) runs it in steps of their own, so that only Apple's notary wait has the release job's longer limit
# (AFK-surf/pion docs/ci-template.md, "Release Exception"):
#   scripts/sign-mac.sh sign out/mac/ScreenReplay.app       a folder of its own made (mktemp), the keychain opened
#                                                           there, the app signed and zipped for the notary under a
#                                                           name of this run's (SIGN_WORK, NOTARY_ZIP, NOTARY_KEYCHAIN
#                                                           into $GITHUB_ENV)
#   xcrun notarytool submit "$NOTARY_ZIP" --keychain-profile AFK-Developer-ID-Keychain --keychain "$NOTARY_KEYCHAIN" --wait
#   scripts/sign-mac.sh finish out/mac/ScreenReplay.app     the ticket stapled, checked, ScreenReplay-mac.zip made
#                                                           (no ticket: this submission's log, found by its zip's name)
#   scripts/sign-mac.sh cleanup                             the keychain closed, SIGN_WORK removed (always, last)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
team=D9AAN3VJK8
profile=AFK-Developer-ID-Keychain
# (the folder `sign` made: this run's own, or as the later steps are told it, SIGN_WORK, taken only where it carries the
# mark `sign` leaves in what it makes and lies in the temp folder: no other folder is ever touched)
work=""
temp_root="${RUNNER_TEMP:-${TMPDIR:-/tmp}}"
mark=.screenreplay-signing-work
adopt_work() {
  local w="${SIGN_WORK:-}"
  case "$w" in
    "${temp_root%/}"/screenreplay-signing.*) ;;
    *) return 0 ;;
  esac
  [ -d "$w" ] && [ ! -L "$w" ] && [ -f "$w/$mark" ] && work="$w"
  return 0
}
set_work() {
  kc="$work/signing.keychain-db"
  zip="$work/$(basename "$work").zip"
}
need_work() {
  if [ -z "$work" ] || [ ! -d "$work" ]; then
    echo "sign-mac.sh: no signing folder (SIGN_WORK) of a sign step of this run" >&2
    exit 1
  fi
  set_work
}

cleanup() {
  [ -n "$work" ] && [ -d "$work" ] && [ -f "$work/$mark" ] || return 0
  set_work
  if [ -f "$work/previous-keychains" ]; then
    local previous=()
    while IFS= read -r line; do
      [ -n "$line" ] && previous+=("$line")
    done < "$work/previous-keychains"
    security list-keychains -d user -s "${previous[@]}" >/dev/null 2>&1 || true
  fi
  security delete-keychain "$kc" >/dev/null 2>&1 || true
  rm -rf "$work"
}

sign_app() {
  local app="$1"
  local helper="$app/Contents/Helpers/ScreenReplay Helper.app"
  : "${MACOS_DEVELOPER_ID_KEYCHAIN_B64_1:?}" "${MACOS_DEVELOPER_ID_KEYCHAIN_B64_2:?}" "${KEYCHAIN_PASSWORD_AFK:?}"
  work=$(mktemp -d "${temp_root%/}/screenreplay-signing.XXXXXX")
  : > "$work/$mark"
  set_work
  if [ -n "${GITHUB_ENV:-}" ]; then
    echo "SIGN_WORK=$work" >> "$GITHUB_ENV"
  fi
  local previous=()
  while IFS= read -r line; do
    line="${line#"${line%%[![:space:]]*}"}"
    previous+=("${line//\"/}")
  done < <(security list-keychains -d user)
  printf '%s\n' "${previous[@]}" > "$work/previous-keychains"

  printf %s "$MACOS_DEVELOPER_ID_KEYCHAIN_B64_1$MACOS_DEVELOPER_ID_KEYCHAIN_B64_2" | tr -d ' \n\r' | base64 -D > "$kc"
  chmod 600 "$kc"
  security unlock-keychain -p "$KEYCHAIN_PASSWORD_AFK" "$kc"
  security set-keychain-settings -lut 7200 "$kc"
  security list-keychains -d user -s "$kc" "${previous[@]}"
  local identity
  identity=$(security find-identity -v -p codesigning "$kc" | sed -n "s/.*\"\(Developer ID Application: .*($team)\)\".*/\1/p" | head -1)
  if [ -z "$identity" ]; then
    echo "sign-mac.sh: no Developer ID Application identity of $team in the signing keychain" >&2
    exit 1
  fi
  echo "sign-mac.sh: signing with $identity"
  sign() { codesign --force --options runtime --timestamp --keychain "$kc" --sign "$identity" "$@"; }
  # (inside out: what is nested first, the app that holds it last)
  sign --entitlements "$ROOT/mac/Entitlements/Helper.entitlements" "$helper"
  sign "$app/Contents/MacOS/ScreenReplayViewer"
  sign "$app"
  codesign --verify --strict --deep -vv "$app"
  ditto -c -k --sequesterRsrc --keepParent "$app" "$zip"
  if [ -n "${GITHUB_ENV:-}" ]; then
    { echo "NOTARY_ZIP=$zip"; echo "NOTARY_KEYCHAIN=$kc"; } >> "$GITHUB_ENV"
  fi
}

# (by hand only: Apple's notary service now and then fails a submit with a server error a later try does not meet; a
# verdict, Invalid as well as Accepted, is never asked again)
notarize() {
  local verdict="" wait_s
  for wait_s in 0 10 30; do
    sleep "$wait_s"
    if verdict=$(xcrun notarytool submit "$zip" --keychain-profile "$profile" --keychain "$kc" --wait --output-format json); then
      break
    fi
    case "$verdict" in *'"status"'*) break ;; esac
    echo "sign-mac.sh: notarytool submit failed with no verdict: trying again" >&2
    verdict=""
  done
  echo "notarytool: $verdict"
  local status id
  status=$(printf %s "$verdict" | /usr/bin/python3 -c 'import json,sys; print(json.load(sys.stdin).get("status",""))' 2>/dev/null || true)
  if [ "$status" != "Accepted" ]; then
    id=$(printf %s "$verdict" | /usr/bin/python3 -c 'import json,sys; print(json.load(sys.stdin).get("id",""))' 2>/dev/null || true)
    [ -n "$id" ] && xcrun notarytool log "$id" --keychain-profile "$profile" --keychain "$kc" || true
    echo "sign-mac.sh: Apple did not notarize: ${status:-no verdict}" >&2
    exit 1
  fi
}

finish() {
  local app="$1"
  # (a ticket only for an app Apple accepted: none stapled, this submission's verdict and log said. The notary step is
  # one bare `notarytool submit` (the CI policy's rule), which keeps no id: the submission is found in the team's
  # history by its zip's name, which only this run's sign step made)
  if ! xcrun stapler staple "$app"; then
    local id
    id=$(xcrun notarytool history --keychain-profile "$profile" --keychain "$kc" --output-format json 2>/dev/null |
      /usr/bin/python3 -c 'import json,sys; n=sys.argv[1]; h=[x for x in json.load(sys.stdin).get("history",[]) if x.get("name")==n]; print(h[0]["id"] if h else "")' "$(basename "$zip")" 2>/dev/null || true)
    if [ -n "$id" ]; then
      xcrun notarytool info "$id" --keychain-profile "$profile" --keychain "$kc" || true
      xcrun notarytool log "$id" --keychain-profile "$profile" --keychain "$kc" || true
    else
      echo "sign-mac.sh: no submission named $(basename "$zip") in the notary's history" >&2
    fi
    echo "sign-mac.sh: no notarization ticket to staple to $app" >&2
    exit 1
  fi
  spctl --assess --type execute -vv "$app"
  local out
  out="$(dirname "$app")/ScreenReplay-mac.zip"
  rm -f "$out"
  (cd "$(dirname "$app")" && ditto -c -k --sequesterRsrc --keepParent "$(basename "$app")" ScreenReplay-mac.zip)
  echo "sign-mac.sh: $out ($(wc -c < "$out") bytes, sha256 $(shasum -a 256 "$out" | cut -d' ' -f1))"
}

case "${1:-}" in
  sign) sign_app "${2:?sign-mac.sh sign <app>}" ;;
  finish) adopt_work; need_work; finish "${2:?sign-mac.sh finish <app>}" ;;
  cleanup) adopt_work; cleanup ;;
  ""|-h|--help) sed -n '2,19p' "$0" >&2; exit 2 ;;
  *)
    trap cleanup EXIT
    sign_app "$1"
    notarize
    finish "$1"
    ;;
esac
