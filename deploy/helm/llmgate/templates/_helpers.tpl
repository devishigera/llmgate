{{/* Name used for every object and label. */}}
{{- define "llmgate.name" -}}
{{- .Chart.Name -}}
{{- end -}}

{{/* Labels put on every object. */}}
{{- define "llmgate.labels" -}}
app.kubernetes.io/name: {{ include "llmgate.name" . }}
app.kubernetes.io/instance: {{ .Release.Name }}
app.kubernetes.io/managed-by: {{ .Release.Service }}
helm.sh/chart: {{ .Chart.Name }}-{{ .Chart.Version }}
{{- end -}}

{{/* Labels the Service uses to find the pods. Must never change after the first install. */}}
{{- define "llmgate.selector" -}}
app.kubernetes.io/name: {{ include "llmgate.name" . }}
{{- end -}}

{{/* Which Secret holds the config file. */}}
{{- define "llmgate.secretName" -}}
{{- if .Values.existingSecret -}}{{ .Values.existingSecret }}{{- else -}}{{ include "llmgate.name" . }}-config{{- end -}}
{{- end -}}
