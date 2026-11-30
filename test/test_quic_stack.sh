#!/usr/bin/env bash
# Central QUIC-stack selection for the shell integration tests.
#
# MOQ_HARNESS_QUIC_STACK chooses the listener stack: mvfst (the default, so an
# unset environment behaves exactly as before), picoquic, or mvfstr (builds
# with -DMOQX_WITH_MVFSTR=ON only). The Python topology harness reads the same
# variable, so one export flips the whole suite.
#
# Source this file; it defines functions only.

MOQ_QUIC_STACK="${MOQ_HARNESS_QUIC_STACK:-mvfst}"
case "$MOQ_QUIC_STACK" in
  mvfst | picoquic | mvfstr) ;;
  *)
    echo "MOQ_HARNESS_QUIC_STACK must be mvfst, picoquic or mvfstr, got '$MOQ_QUIC_STACK'" >&2
    exit 1
    ;;
esac

# Writes the stack and tls keys of a `listeners.<name>` entry, indented to sit
# under the name key. Picoquic and mvfstr reject `insecure: true`, so they serve
# a self-signed localhost cert generated into $1, the caller's temp directory.
moq_listener_stack_yaml() {
  if [[ "$MOQ_QUIC_STACK" = mvfst ]]; then
    printf '    tls:\n      insecure: true\n'
    return
  fi
  local dir="${1:?moq_listener_stack_yaml needs a directory to hold the generated cert}"
  local cert="$dir/moqx-test-cert.pem"
  local key="$dir/moqx-test-key.pem"
  if [[ ! -f "$cert" ]]; then
    openssl req -x509 -newkey rsa:2048 -nodes \
      -keyout "$key" -out "$cert" -days 1 \
      -subj "/CN=localhost" -addext "subjectAltName=DNS:localhost" \
      >/dev/null 2>&1 || {
      echo "openssl could not generate a test cert in $dir" >&2
      exit 1
    }
  fi
  printf '    quic_stack: %s\n    tls:\n      insecure: false\n      cert_file: "%s"\n      key_file: "%s"\n' \
    "$MOQ_QUIC_STACK" "$cert" "$key"
}

# Writes the services[].match path entry. Picoquic's WebTransport endpoint
# table only matches exact paths; under a prefix it registers no endpoints at
# all and rejects every connection.
moq_service_path_yaml() {
  if [[ "$MOQ_QUIC_STACK" = picoquic ]]; then
    printf '        path: {exact: "/moq-relay"}\n'
  else
    printf '        path: {prefix: "/"}\n'
  fi
}

# Prints the actor flag that selects raw QUIC (moqt-NN ALPNs) when the stack is
# mvfstr, whose listener serves no WebTransport over HTTP/3; nothing otherwise.
moq_actor_transport_flag() {
  if [[ "$MOQ_QUIC_STACK" = mvfstr ]]; then
    printf '%s\n' '--quic_transport=true'
  fi
}

# moq_exec_relay_logged LOG CMD...: run in the background (`... &`), it becomes
# CMD (so $! is the relay's pid) with its stderr also appended to LOG, where the
# mvfstr assertions below look for the listener-start line.
moq_exec_relay_logged() {
  local log="${1:?moq_exec_relay_logged needs a log path}"
  shift
  exec "$@" 2> >(tee -a "$log" >&2)
}

# Retries for a few seconds, since moqx writes lines below WARN asynchronously.
_moq_log_has() {
  local log=$1 pattern=$2
  for _ in $(seq 1 30); do
    grep -qE "$pattern" "$log" 2>/dev/null && return 0
    sleep 0.1
  done
  return 1
}

# moq_expect_mvfstr_listener LOG: on mvfstr, LOG must show the mvfstr
# listener-start line, so a run that silently fell back to another stack fails.
# A no-op on the other stacks.
moq_expect_mvfstr_listener() {
  [[ "$MOQ_QUIC_STACK" = mvfstr ]] || return 0
  local log="${1:?moq_expect_mvfstr_listener needs the relay log}"
  if ! _moq_log_has "$log" 'mvfstr listener: serving '; then
    echo "FAIL: the relay log has no mvfstr listener-start line" >&2
    return 1
  fi
  echo "PASS: mvfstr listener started"
}

# _moq_metric BODY NAME: the value of NAME's sample in the /metrics text BODY;
# empty when there is none.
_moq_metric() {
  awk -v name="$2" '$1 == name { print $2; exit }' <<<"$1"
}

# moq_expect_mvfstr_served LOG ADMIN_URL: the listener assertion, then on the
# relay's /metrics (ADMIN_URL is its admin base URL, http://host:port) an mvfstr
# collector reporting (moqx_mvfstr_workers present) and at least one QUIC
# connection created (moqx_quicConnectionsCreated_total >= 1). Polls for the
# listener check's 30 tries plus one 1 s stats harvest period. A no-op on the
# other stacks.
moq_expect_mvfstr_served() {
  [[ "$MOQ_QUIC_STACK" = mvfstr ]] || return 0
  local log="${1:?moq_expect_mvfstr_served needs the relay log}"
  local admin="${2:?moq_expect_mvfstr_served needs the admin URL of the relay}"
  moq_expect_mvfstr_listener "$log" || return 1
  local body workers="" created=""
  for _ in $(seq 1 40); do
    body=$(curl -sf "$admin/metrics" 2>/dev/null || true)
    workers=$(_moq_metric "$body" moqx_mvfstr_workers)
    created=$(_moq_metric "$body" moqx_quicConnectionsCreated_total)
    if [[ -n "$workers" ]] && awk -v n="${created:-0}" 'BEGIN { exit !(n >= 1) }'; then
      echo "PASS: mvfstr served a connection (moqx_mvfstr_workers $workers," \
        "moqx_quicConnectionsCreated_total $created)"
      return 0
    fi
    sleep 0.1
  done
  echo "FAIL: the relay's /metrics shows no connection served by mvfstr" \
    "(moqx_mvfstr_workers '$workers', moqx_quicConnectionsCreated_total '$created')" >&2
  return 1
}
