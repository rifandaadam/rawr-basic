package com.rawr.basic.integration

object InternalTraceNative {
    init {
        System.loadLibrary("rawrcam_native")
    }

    external fun recordZslArtifactPublished(success: Boolean, bytes: Long)
}
