#!/usr/bin/env bash
# Runs `ksim schedule` as a second scheduler on a real (kind) cluster, end to end: creates a
# cluster with 3 workers (one disk=ssd, one tainted), applies examples/k8s/cpp-scheduler-demo.yaml,
# checks that every pod that should run does and that the other two stay pending, prints
# the metrics, then stops ksim with SIGTERM and checks that it exits cleanly.
# Needs docker, kind, kubectl and curl. KSIM=<path> picks the binary. The cluster is kept:
#   kind delete cluster --name "${KSIM_KIND_CLUSTER:-ksim-schedule}"
set -euo pipefail
cd "$(dirname "$0")/.."

for tool in docker kind kubectl curl; do
  command -v "$tool" >/dev/null || { echo "kind-schedule.sh: '$tool' is not on PATH; it needs docker, kind, kubectl and curl" >&2; exit 1; }
done
KSIM="${KSIM:-build/release/apps/ksim}"
[ -x "$KSIM" ] || { echo "kind-schedule.sh: no ksim binary at '$KSIM'; build it or set KSIM" >&2; exit 1; }

CLUSTER="${KSIM_KIND_CLUSTER:-ksim-schedule}"
PROXY_PORT="${KSIM_PROXY_PORT:-8011}"
METRICS_PORT="${KSIM_METRICS_PORT:-9464}"
# A kubeconfig of its own: `kind create` would otherwise switch your current kubectl context.
export KUBECONFIG="$(mktemp)"
LOG="$(mktemp)"
PIDS=()
cleanup() {
  [ "${#PIDS[@]}" -eq 0 ] || kill "${PIDS[@]}" 2>/dev/null || true
  rm -f "$KUBECONFIG" "$LOG"
}
trap cleanup EXIT


if kind get clusters | grep -qx "$CLUSTER"; then
  echo "kind cluster '$CLUSTER' already exists; reusing it"
  kind export kubeconfig --name "$CLUSTER"
else
  kind create cluster --name "$CLUSTER" --wait 120s --config - <<'YAML'
kind: Cluster
apiVersion: kind.x-k8s.io/v1alpha4
nodes:
  - role: control-plane
  - role: worker
  - role: worker
  - role: worker
YAML
fi
# New nodes keep a NoSchedule taint until they are Ready.
kubectl wait --for=condition=Ready node --all --timeout=120s
kubectl label node "$CLUSTER-worker" disk=ssd --overwrite
kubectl taint node "$CLUSTER-worker3" dedicated=batch:NoSchedule --overwrite

kubectl proxy --port "$PROXY_PORT" >/dev/null &
PIDS+=($!)
until curl -fs "http://127.0.0.1:$PROXY_PORT/healthz" >/dev/null; do
  kill -0 "${PIDS[0]}" || { echo "kubectl proxy did not start" >&2; exit 1; }
  sleep 0.2
done
"$KSIM" schedule --api "http://127.0.0.1:$PROXY_PORT" --metrics-port "$METRICS_PORT" 2>"$LOG" &
KSIM_PID=$!
PIDS+=("$KSIM_PID")

kubectl apply -f examples/k8s/cpp-scheduler-demo.yaml
if ! kubectl rollout status deploy/web --timeout=120s || ! kubectl rollout status deploy/db --timeout=120s ||
   ! kubectl rollout status deploy/cache --timeout=120s; then
  echo "the demo workloads did not all start; ksim's log:" >&2
  cat "$LOG" >&2
  exit 1
fi
kubectl get pods -o wide

for pod in too-big not-modelled; do
  node=$(kubectl get pod "$pod" -o jsonpath='{.spec.nodeName}')
  [ -z "$node" ] || { echo "pod $pod should be pending but is on $node" >&2; exit 1; }
done
off_ssd=$(kubectl get pods -l app=db -o jsonpath='{range .items[*]}{.spec.nodeName}{"\n"}{end}' | grep -cvx "$CLUSTER-worker" || true)
[ "$off_ssd" -eq 0 ] || { echo "$off_ssd db pods are not on the ssd node" >&2; exit 1; }

echo; echo "--- metrics"
curl -fs "http://127.0.0.1:$METRICS_PORT/metrics" | grep -v '^#' | grep -v _bucket
kill -TERM "$KSIM_PID"
status=0; wait "$KSIM_PID" || status=$?
PIDS=("${PIDS[0]}")
echo; echo "--- log"; cat "$LOG"
[ "$status" -eq 0 ] || { echo "ksim exited with $status after SIGTERM" >&2; exit 1; }
echo; echo "OK: placed by ksim, refused what it should, stopped cleanly. The pods keep running in cluster '$CLUSTER';"
echo "look at them with: kind export kubeconfig --name $CLUSTER && kubectl get pods -o wide"
