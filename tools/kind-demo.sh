#!/usr/bin/env bash
# Creates a small kind cluster for trying `ksim serve --kube-proxy` against real Kubernetes:
# 1 control-plane + 3 workers, one worker labelled disk=ssd, one tainted dedicated=batch:NoSchedule,
# and two deployments: web (node selector disk=ssd) and cache (required pod anti-affinity,
# one replica per node).
# Needs docker, kind and kubectl. Delete the cluster afterwards with:
#   kind delete cluster --name "${KSIM_KIND_CLUSTER:-ksim-demo}"
set -euo pipefail

for tool in docker kind kubectl; do
  command -v "$tool" >/dev/null || { echo "kind-demo.sh: '$tool' is not on PATH; it needs docker, kind and kubectl" >&2; exit 1; }
done

CLUSTER="${KSIM_KIND_CLUSTER:-ksim-demo}"
CTX="kind-$CLUSTER"

if kind get clusters | grep -qx "$CLUSTER"; then
  echo "kind cluster '$CLUSTER' already exists; reusing it"
else
  kind create cluster --name "$CLUSTER" --wait 120s --config - <<'EOF'
kind: Cluster
apiVersion: kind.x-k8s.io/v1alpha4
nodes:
  - role: control-plane
  - role: worker
  - role: worker
  - role: worker
EOF
fi

K=(kubectl --context "$CTX")
# Not `mapfile < <(kubectl ...)`: a failing kubectl there would only show up as 0 workers.
NODES=$("${K[@]}" get nodes -l '!node-role.kubernetes.io/control-plane' -o name)
mapfile -t WORKERS < <(sed -n 's|^node/||p' <<<"$NODES" | sort)  # -n...p: no empty line when there are no workers
[ "${#WORKERS[@]}" -eq 3 ] || { echo "expected 3 workers, found ${#WORKERS[@]}" >&2; exit 1; }

"${K[@]}" label nodes "${WORKERS[0]}" disk=ssd --overwrite
"${K[@]}" taint nodes "${WORKERS[2]}" dedicated=batch:NoSchedule --overwrite

"${K[@]}" apply -f - <<'EOF'
apiVersion: apps/v1
kind: Deployment
metadata:
  name: web
spec:
  replicas: 2
  selector:
    matchLabels: {app: web}
  template:
    metadata:
      labels: {app: web}
    spec:
      nodeSelector: {disk: ssd}
      containers:
        - name: web
          image: registry.k8s.io/pause:3.10
          resources:
            requests: {cpu: 100m, memory: 64Mi}
---
apiVersion: apps/v1
kind: Deployment
metadata:
  name: cache
spec:
  replicas: 2
  selector:
    matchLabels: {app: cache}
  template:
    metadata:
      labels: {app: cache}
    spec:
      affinity:
        podAntiAffinity:
          requiredDuringSchedulingIgnoredDuringExecution:
            - labelSelector:
                matchLabels: {app: cache}
              topologyKey: kubernetes.io/hostname
      containers:
        - name: cache
          image: registry.k8s.io/pause:3.10
          resources:
            requests: {cpu: 250m, memory: 256Mi}
EOF

"${K[@]}" rollout status deploy/web deploy/cache --timeout=120s || true
"${K[@]}" get pods -o wide

cat <<EOF

Cluster '$CLUSTER' is ready. In one terminal:
  kubectl --context $CTX proxy --port 8001
In another, from the ksim checkout:
  build/release/apps/ksim serve --kube-proxy http://127.0.0.1:8001
Then open http://localhost:3000 and try, for example:
  kubectl --context $CTX scale deploy/web --replicas=6
  kubectl --context $CTX cordon ${WORKERS[1]}
EOF
