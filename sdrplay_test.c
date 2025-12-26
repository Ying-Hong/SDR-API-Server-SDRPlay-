#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <winsock2.h>
#include <windows.h>
#include <process.h>

#include "sdrplay_api.h"
#include "sdrplay_api_rspDx.h"

#pragma comment(lib, "ws2_32.lib")

#define MAX_CLIENTS 8
#define TCP_PORT 12345
#define PACKET_MAGIC 0x53505244  // "SPRD"
#define IQ_SAMPLES_PER_PACKET 4096
#define RECORD_SECONDS 180
#define SAMPLE_RATE 2000000  // 2MHz
#define NUM_CHANNELS 2
#define BITS_PER_SAMPLE 16

SOCKET clientSockets[MAX_CLIENTS];
SOCKET listenSocket = INVALID_SOCKET;
CRITICAL_SECTION clientLock;

sdrplay_api_DeviceT dev;
sdrplay_api_DeviceParamsT* deviceParams = NULL;

FILE* iqFile = NULL;
char currentWavFilename[256];
time_t fileStartTime = 0;

void WriteWavHeader(FILE* file, int dataLen)
{
    int byteRate = SAMPLE_RATE * NUM_CHANNELS * (BITS_PER_SAMPLE / 8);
    int blockAlign = NUM_CHANNELS * (BITS_PER_SAMPLE / 8);
    int chunkSize = 36 + dataLen;

    short numChannels = NUM_CHANNELS;
    int sampleRate = SAMPLE_RATE;
    short bitsPerSample = BITS_PER_SAMPLE;

    fseek(file, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, file);
    fwrite(&chunkSize, 4, 1, file);
    fwrite("WAVE", 1, 4, file);
    fwrite("fmt ", 1, 4, file);

    int subchunk1Size = 16;
    short audioFormat = 1;
    fwrite(&subchunk1Size, 4, 1, file);
    fwrite(&audioFormat, 2, 1, file);
    fwrite(&numChannels, 2, 1, file);
    fwrite(&sampleRate, 4, 1, file);
    fwrite(&byteRate, 4, 1, file);
    fwrite(&blockAlign, 2, 1, file);
    fwrite(&bitsPerSample, 2, 1, file);
    fwrite("data", 1, 4, file);
    fwrite(&dataLen, 4, 1, file);
}

void OpenNewWavFile()
{
    if (iqFile) {
        int dataLen = ftell(iqFile) - 44;
        WriteWavHeader(iqFile, dataLen);
        fclose(iqFile);
    }

    time_t now = time(NULL);
    struct tm* tm_info = localtime(&now);
    strftime(currentWavFilename, sizeof(currentWavFilename), "iq_%Y%m%d_%H%M%S.wav", tm_info);
    iqFile = fopen(currentWavFilename, "wb");

    // Placeholder header
    uint8_t header[44] = { 0 };
    fwrite(header, 1, 44, iqFile);

    fileStartTime = now;
}

void StartTCPServer()
{
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    listenSocket = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in server;
    server.sin_family = AF_INET;
    server.sin_addr.s_addr = INADDR_ANY;
    server.sin_port = htons(TCP_PORT);

    bind(listenSocket, (struct sockaddr*)&server, sizeof(server));
    listen(listenSocket, 8);
    printf("[TCP] Listening on port %d...\n", TCP_PORT);

    u_long mode = 1;
    ioctlsocket(listenSocket, FIONBIO, &mode);

    for (int i = 0; i < MAX_CLIENTS; i++) clientSockets[i] = INVALID_SOCKET;
    InitializeCriticalSection(&clientLock);
}

void AcceptNewClients()
{
    SOCKET newSock = accept(listenSocket, NULL, NULL);
    if (newSock != INVALID_SOCKET) {
        EnterCriticalSection(&clientLock);
        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (clientSockets[i] == INVALID_SOCKET) {
                clientSockets[i] = newSock;
                printf("[TCP] Client connected (slot %d)\n", i);
                LeaveCriticalSection(&clientLock);
                return;
            }
        }
        closesocket(newSock);
        LeaveCriticalSection(&clientLock);
    }
}

void SendToAllClients(char* buffer, int length)
{
    EnterCriticalSection(&clientLock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clientSockets[i] != INVALID_SOCKET) {
            int sent = send(clientSockets[i], buffer, length, 0);
            if (sent <= 0) {
                closesocket(clientSockets[i]);
                clientSockets[i] = INVALID_SOCKET;
                printf("[TCP] Client %d disconnected\n", i);
            }
        }
    }
    LeaveCriticalSection(&clientLock);
}

void StreamCallback(short* xi, short* xq, sdrplay_api_StreamCbParamsT* params,
    unsigned int numSamples, unsigned int reset, void* cbContext)
{
    // 模式一：本地錄音，每 3 分鐘切檔
    if (!iqFile || (time(NULL) - fileStartTime >= RECORD_SECONDS)) {
        OpenNewWavFile();
    }

    for (unsigned int i = 0; i < numSamples; i++) {
        fwrite(&xi[i], sizeof(short), 1, iqFile);
        fwrite(&xq[i], sizeof(short), 1, iqFile);
    }

    // 模式二：送出 TCP 封包
    char packet[8 + IQ_SAMPLES_PER_PACKET * 2 * sizeof(short)];
    struct {
        uint32_t magic;
        uint32_t length;
    } header;
    header.magic = PACKET_MAGIC;
    header.length = numSamples * 2 * sizeof(short);

    memcpy(packet, &header, sizeof(header));
    int offset = sizeof(header);
    for (unsigned int i = 0; i < numSamples; i++) {
        memcpy(packet + offset, &xi[i], 2); offset += 2;
        memcpy(packet + offset, &xq[i], 2); offset += 2;
    }

    AcceptNewClients();
    SendToAllClients(packet, offset);
}

void EventCallback(sdrplay_api_EventT eventId, sdrplay_api_TunerSelectT tuner,
    sdrplay_api_EventParamsT* params, void* cbContext)
{
    switch (eventId)
    {
    case sdrplay_api_GainChange:
        printf("[EVENT] Gain Change: gRdB=%d, LNA=%d, currGain=%.2f\n",
            params->gainParams.gRdB,
            params->gainParams.lnaGRdB,
            params->gainParams.currGain);
        break;
    case sdrplay_api_PowerOverloadChange:
        printf("[EVENT] Overload Event: %d\n", params->powerOverloadParams.powerOverloadChangeType);
        break;
    case sdrplay_api_DeviceRemoved:
        printf("[EVENT] Device Removed!\n");
        break;
    default:
        break;
    }
}

void applyUpdate(sdrplay_api_ReasonForUpdateT reason)
{
    sdrplay_api_Update(dev.dev, sdrplay_api_Tuner_A, reason, sdrplay_api_Update_Ext1_None);
}

int main()
{
    sdrplay_api_ErrT err;
    sdrplay_api_DeviceT devices[4];
    unsigned int numDevs = 0;

    printf("=== SDRplay RSPdx WAV + TCP Stream ===\n");

    StartTCPServer();
    OpenNewWavFile();

    if ((err = sdrplay_api_Open()) != sdrplay_api_Success)
    {
        printf("Open failed: %s\n", sdrplay_api_GetErrorString(err));
        return -1;
    }

    if ((err = sdrplay_api_GetDevices(devices, &numDevs, 4)) != sdrplay_api_Success || numDevs == 0)
    {
        printf("No devices found\n");
        sdrplay_api_Close();
        return -1;
    }

    dev = devices[0];
    printf("Found device: %s (hwVer=%d)\n", dev.SerNo, dev.hwVer);

    if ((err = sdrplay_api_SelectDevice(&dev)) != sdrplay_api_Success)
    {
        printf("SelectDevice failed: %s\n", sdrplay_api_GetErrorString(err));
        sdrplay_api_Close();
        return -1;
    }

    if ((err = sdrplay_api_GetDeviceParams(dev.dev, &deviceParams)) != sdrplay_api_Success)
    {
        printf("GetDeviceParams failed: %s\n", sdrplay_api_GetErrorString(err));
        goto cleanup;
    }

    deviceParams->rxChannelA->tunerParams.rfFreq.rfHz = 100e6;
    deviceParams->rxChannelA->tunerParams.bwType = sdrplay_api_BW_1_536;
    deviceParams->rxChannelA->tunerParams.ifType = sdrplay_api_IF_Zero;
    deviceParams->rxChannelA->tunerParams.gain.gRdB = 50;
    deviceParams->rxChannelA->tunerParams.loMode = sdrplay_api_LO_Auto;
    deviceParams->devParams->rspDxParams.antennaSel = sdrplay_api_RspDx_ANTENNA_A;
    deviceParams->devParams->rspDxParams.biasTEnable = 0;

    sdrplay_api_CallbackFnsT cbFns;
    cbFns.StreamACbFn = StreamCallback;
    cbFns.StreamBCbFn = NULL;
    cbFns.EventCbFn = EventCallback;

    if ((err = sdrplay_api_Init(dev.dev, &cbFns, NULL)) != sdrplay_api_Success)
    {
        printf("Init failed: %s\n", sdrplay_api_GetErrorString(err));
        goto cleanup;
    }

    printf("Init success. Press Ctrl+C to stop.\n");
    //while (1) Sleep(1000);
    printf("Commands: f=freq, g=gain, q=quit\n");
    while (1) {
        if (_kbhit()) {
            char cmd = _getch();
            if (cmd == 'f') {
                double newFreq;
                printf("\nEnter frequency (MHz): ");
                scanf("%lf", &newFreq);
                deviceParams->rxChannelA->tunerParams.rfFreq.rfHz = newFreq * 1e6;
                applyUpdate(sdrplay_api_Update_Tuner_Frf);
                printf("Frequency updated to %.2f MHz\n", newFreq);
            }
            else if (cmd == 'g') {
                int newGain;
                printf("\nEnter gain reduction (dB): ");
                scanf("%d", &newGain);
                deviceParams->rxChannelA->tunerParams.gain.gRdB = newGain;
                applyUpdate(sdrplay_api_Update_Tuner_Gr);
                printf("Gain updated to %d dB\n", newGain);
            }
            else if (cmd == 'q') break;
        }
        Sleep(100);
    }

    sdrplay_api_Uninit(dev.dev);

cleanup:
    if (iqFile) {
        int dataLen = ftell(iqFile) - 44;
        WriteWavHeader(iqFile, dataLen);
        fclose(iqFile);
    }

    sdrplay_api_ReleaseDevice(&dev);
    sdrplay_api_Close();
    WSACleanup();
    return 0;
}
