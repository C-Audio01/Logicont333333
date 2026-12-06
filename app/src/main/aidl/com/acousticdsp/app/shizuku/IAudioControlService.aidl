package com.acousticdsp.app.shizuku;

interface IAudioControlService {
    void destroy();
    int[] listActiveAudioSessions();
    boolean setPackageCaptureAllowed(String packageName, boolean allowed);
    boolean attachGlobalEq(boolean enabled, float preGainDb, in float[] freqs, in float[] gains, in float[] qs);
    String getServiceDiagnostics();
}
