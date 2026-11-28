#!/bin/bash
# Entrypoint for the Mumble video server container image.
#
# A drop-in for the official image (mumblevoip/mumble-server, https://github.com/mumble-voip/mumble-docker):
# the same /data volume, ports, MUMBLE_CONFIG_* variables, /run/secrets files, PUID/PGID and MUMBLE_*
# switches, so a docker run line or compose file written for that image works with this one unchanged.
# Ported from that project's entrypoint.sh (BSD-3-Clause, Copyright (c) 2022, Mumble). Differences:
#
#   - The server here is always the 1.6+ command line, so there is no version sniffing for legacy flags.
#   - A /data/mumble-server.ini from this image's earlier releases (which seeded and then read that file)
#     is still used as the config when present, so existing volumes keep working.
#   - Privileges are dropped with setpriv rather than su-exec.
#   - A chown that fails (a read-only bind mount, say) is a warning, not a failed start.
#
# Configuration (same meaning as upstream):
#   MUMBLE_CONFIG_<option>          any mumble-server.ini option; case and underscores are ignored
#   /run/secrets/MUMBLE_CONFIG_<option>   the same, read from a docker/podman secret
#   MUMBLE_SUPERUSER_PASSWORD       (or /run/secrets/MUMBLE_SUPERUSER_PASSWORD) SuperUser password
#   MUMBLE_CUSTOM_CONFIG_FILE       use this ini as-is; all MUMBLE_CONFIG_* are ignored
#   MUMBLE_ACCEPT_UNKNOWN_SETTINGS  true: pass MUMBLE_CONFIG_* names the option list doesn't know as-is
#   MUMBLE_CHOWN_DATA               false: leave the ownership of /data alone
#   MUMBLE_VERBOSE                  true: verbose server logging
#   PUID / PGID                     uid/gid the server runs as and that owns /data (default 10000)
set -e

log() {
	echo "[mumble] $*"
}

export PUID=${PUID:-10000}
export PGID=${PGID:-10000}
MUMBLE_CHOWN_DATA=${MUMBLE_CHOWN_DATA:-true}

readonly DATA_DIR="/data"
# The documented option list (auxiliary_files/mumble-server.ini); every option in it appears as `name=`
# or a commented `;name=`, which is how MUMBLE_CONFIG_* names are matched to real option spellings.
readonly BARE_BONES_CONFIG_FILE="/etc/mumble/bare_config.ini"
readonly CONFIG_REGEX="^(\;|\#)?\ *([a-zA-Z_0-9]+)=.*"
readonly LEGACY_CONFIG_FILE="${DATA_DIR}/mumble-server.ini"
CONFIG_FILE="${DATA_DIR}/mumble_server_config.ini"

readonly SENSITIVE_CONFIGS=(
	"dbPassword"
	"icesecretread"
	"icesecretwrite"
	"serverpassword"
	"registerpassword"
	"sslPassPhrase"
)

if [[ "$1" = "bash" || "$1" = "sh" ]]; then
	log "Dropping into interactive BASH session"
	exec "${@}"
fi

readarray -t existing_config_options < <(sed -En "s/$CONFIG_REGEX/\2/p" "$BARE_BONES_CONFIG_FILE")

declare -a server_invocation=("${@}")
declare -a used_configs

server_invocation+=("--foreground")

normalize_name() {
	local uppercase="${1^^}"
	echo "${uppercase//_/}"
}

declare -A option_for
for config in "${existing_config_options[@]}"; do
	option_for["$(normalize_name "$config")"]="$config"
done

array_contains() {
	local array_expansion="$1[@]" seeking="$2"
	for element in "${!array_expansion}"; do
		[[ "$element" = "$seeking" ]] && return 0
	done
	return 1
}

set_config() {
	local config_name="$1" config_value="$2" is_default="$3"
	local apply_value=true

	# Don't use a default value if the user already set one.
	[[ "$is_default" = true ]] && array_contains "used_configs" "$config_name" && apply_value=false
	[[ "$apply_value" != true ]] && return 0

	if array_contains "SENSITIVE_CONFIGS" "$config_name"; then
		log "Setting config \"$config_name\" to: *********"
	else
		log "Setting config \"$config_name\" to: '$config_value'"
	fi
	used_configs+=("$config_name")
	echo "${config_name}=${config_value}" >> "$CONFIG_FILE"
}

has_config_input() {
	printenv | grep -q '^MUMBLE_CONFIG_' && return 0
	ls /run/secrets 2> /dev/null | grep -q '^MUMBLE_CONFIG_'
}

if [[ -z "$MUMBLE_CUSTOM_CONFIG_FILE" && -f "$LEGACY_CONFIG_FILE" ]]; then
	log "Found $LEGACY_CONFIG_FILE (written by an earlier release of this image); using it as the config file"
	MUMBLE_CUSTOM_CONFIG_FILE="$LEGACY_CONFIG_FILE"
fi

if [[ -f "$MUMBLE_CUSTOM_CONFIG_FILE" ]]; then
	log "Using manually specified config file at $MUMBLE_CUSTOM_CONFIG_FILE"
	if has_config_input; then
		log "[WARNING]: MUMBLE_CONFIG_* variables/secrets are set but IGNORED while a config file is in use"
	else
		log "All MUMBLE_CONFIG variables will be ignored"
	fi
	CONFIG_FILE="$MUMBLE_CUSTOM_CONFIG_FILE"
else
	echo -e "# Config file automatically generated from the MUMBLE_CONFIG_* environment variables" > "${CONFIG_FILE}"
	echo -e "# or secrets in /run/secrets/MUMBLE_CONFIG_* files\n" >> "${CONFIG_FILE}"

	while IFS='=' read -d '' -r var value; do
		config_option="${option_for[$(normalize_name "$var")]}"
		if [[ -z "$config_option" ]]; then
			if [[ "$MUMBLE_ACCEPT_UNKNOWN_SETTINGS" = true ]]; then
				log "[WARNING]: Unable to find config corresponding to variable \"$var\". Make sure that it is correctly spelled, using it as-is"
				set_config "$var" "$value"
			else
				>&2 log "[ERROR]: Unable to find config corresponding to variable \"$var\""
				exit 1
			fi
		else
			set_config "$config_option" "$value"
		fi
	done < <(printenv --null | sed -zn 's/^MUMBLE_CONFIG_//p')

	while read -r var; do
		config_option="${option_for[$(normalize_name "$var")]}"
		secret_file="/run/secrets/MUMBLE_CONFIG_$var"
		value="$(cat "$secret_file")"
		if [[ -z "$config_option" ]]; then
			if [[ "$MUMBLE_ACCEPT_UNKNOWN_SETTINGS" = true ]]; then
				log "[WARNING]: Unable to find config corresponding to container secret \"$secret_file\". Make sure that it is correctly spelled, using it as-is"
				set_config "$var" "$value"
			else
				>&2 log "[ERROR]: Unable to find config corresponding to container secret \"$secret_file\""
				exit 1
			fi
		else
			set_config "$config_option" "$value"
		fi
	done < <(ls /run/secrets 2> /dev/null | sed -n 's/^MUMBLE_CONFIG_//p')

	# Defaults, each applied only if not set above. A volume from a murmur-era image keeps its database.
	OLD_DB_FILE="${DATA_DIR}/murmur.sqlite"
	if [[ -f "$OLD_DB_FILE" ]]; then
		set_config "database" "$OLD_DB_FILE" true
	else
		set_config "database" "${DATA_DIR}/mumble-server.sqlite" true
	fi
	set_config "ice" "\"tcp -h 127.0.0.1 -p 6502\"" true
	if ! array_contains "used_configs" "welcometextfile"; then
		set_config "welcometext" "\"<br />Welcome to this server, running the Mumble video server image.<br />Enjoy your stay!<br />\"" true
	fi
	set_config "port" 64738 true
	set_config "users" 100 true

	{ # Ice section
		echo -e "\n[Ice]"
		echo "Ice.Warn.UnknownProperties=1"
		echo "Ice.MessageSizeMax=65536"
	} >> "$CONFIG_FILE"
fi

[[ "$MUMBLE_VERBOSE" = true ]] && server_invocation+=("--verbose")
server_invocation+=("--ini" "${CONFIG_FILE}")

if [[ -f /run/secrets/MUMBLE_SUPERUSER_PASSWORD ]]; then
	MUMBLE_SUPERUSER_PASSWORD="$(cat /run/secrets/MUMBLE_SUPERUSER_PASSWORD)"
	log "Read superuser password from container secret"
fi

if [[ -n "${MUMBLE_SUPERUSER_PASSWORD}" ]]; then
	"${server_invocation[@]}" --set-su-pw "$MUMBLE_SUPERUSER_PASSWORD"
	log "Successfully configured superuser password"
fi

# Give /data to the server's user, unless disabled or running unprivileged anyway.
if [[ "$(id -u)" = "0" ]] && [[ "${PUID}" != "0" ]] && [[ "${MUMBLE_CHOWN_DATA}" = true ]]; then
	if ! chown -R "${PUID}:${PGID}" "${DATA_DIR}" 2> /dev/null; then
		log "[WARNING]: could not change the ownership of everything in ${DATA_DIR} to ${PUID}:${PGID} (read-only mount?)"
	fi
fi

log "Running Mumble server as uid=${PUID} gid=${PGID}"
log "\"${DATA_DIR}\" has the following permissions set:"
log "  $(stat ${DATA_DIR} --printf='%A, owner: "%U" (UID: %u), group: "%G" (GID: %g)')"
log "Command run to start the service : ${server_invocation[*]}"
log "Starting..."

if [[ "$(id -u)" = "0" ]] && [[ "${PUID}" != "0" ]]; then
	exec setpriv --reuid="${PUID}" --regid="${PGID}" --clear-groups -- "${server_invocation[@]}"
else
	exec "${server_invocation[@]}"
fi
