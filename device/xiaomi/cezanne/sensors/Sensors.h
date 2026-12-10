/*
 * Sensors HAL (AIDL ISensors V3) on the SCP sensor hub's /dev/hf_manager
 * (Arch port mainline/scp/sensor): the hub's accelerometer, gyroscope (also
 * uncalibrated), magnetometer (also uncalibrated; the hub calibrates it),
 * front light, proximity, step detector / counter and significant motion,
 * passed on as the hub sends them (its timestamps are CLOCK_BOOTTIME
 * already). The framework computes the fusion sensors (rotation vectors,
 * gravity, linear acceleration, orientation) from them. Event / wake lock queue handling
 * as in AOSP's example (hardware/interfaces/sensors/aidl/default,
 * Copyright (C) 2021 The Android Open Source Project, Apache-2.0).
 */
#pragma once

#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <aidl/android/hardware/sensors/BnSensors.h>
#include <android-base/thread_annotations.h>
#include <fmq/AidlMessageQueue.h>

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "hf_manager.h"

struct AHardwareBuffer;

namespace aidl::android::hardware::sensors {

using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;
using ::android::AidlMessageQueue;
using ::android::hardware::EventFlag;

class Sensors : public BnSensors {
  public:
    Sensors();
    ~Sensors() override;

    ndk::ScopedAStatus activate(int32_t sensorHandle, bool enabled) override;
    ndk::ScopedAStatus batch(int32_t sensorHandle, int64_t samplingPeriodNs,
                             int64_t maxReportLatencyNs) override;
    ndk::ScopedAStatus configDirectReport(int32_t sensorHandle, int32_t channelHandle,
                                          ISensors::RateLevel rate,
                                          int32_t* _aidl_return) override;
    ndk::ScopedAStatus flush(int32_t sensorHandle) override;
    ndk::ScopedAStatus getSensorsList(std::vector<SensorInfo>* _aidl_return) override;
    ndk::ScopedAStatus initialize(
            const MQDescriptor<Event, SynchronizedReadWrite>& eventQueueDescriptor,
            const MQDescriptor<int32_t, SynchronizedReadWrite>& wakeLockDescriptor,
            const std::shared_ptr<ISensorsCallback>& sensorsCallback) override;
    ndk::ScopedAStatus injectSensorData(const Event& event) override;
    ndk::ScopedAStatus registerDirectChannel(const ISensors::SharedMemInfo& mem,
                                             int32_t* _aidl_return) override;
    ndk::ScopedAStatus setOperationMode(ISensors::OperationMode mode) override;
    ndk::ScopedAStatus unregisterDirectChannel(int32_t channelHandle) override;

  private:
    struct HubSensor {
        uint8_t hubType;
        SensorInfo info;
        // set by activate() / batch(); last value of an on-change sensor
        bool enabled;
        int64_t periodNs;
        bool haveLast;
        float last;
        // pick-up gesture: when it was enabled, and its last hub event
        int64_t enabledAt = 0;
        int64_t lastEventAt = 0;
        bool upright = false;
        // the fastest direct report of it (0: none)
        int64_t directPeriodNs = 0;
        // batch(): how long its events may wait in the hub's FIFO
        int64_t latencyNs = 0;
    };
    // a direct channel: the client's memory, a ring of sensors_event_t records
    struct Report {
        int64_t periodNs;
        int64_t lastNs;
    };
    struct Channel {
        uint8_t* base = nullptr;
        size_t size = 0, offset = 0;
        uint32_t counter = 0;
        ::AHardwareBuffer* buffer = nullptr;   // gralloc: locked while registered
        std::map<int32_t, Report> reports;          // by sensor handle
    };
    void updateDirect(HubSensor* s) REQUIRES(mStateLock);
    void writeDirect(const Event& ev) REQUIRES(mStateLock);
    std::map<int32_t, Channel> mChannels GUARDED_BY(mStateLock);
    int32_t mNextChannel GUARDED_BY(mStateLock) = 1;

    HubSensor* find(int32_t handle) REQUIRES(mStateLock);
    bool hubCommand(uint8_t type, uint8_t action, int64_t delayNs, int64_t latencyNs = 0);
    void updateHub(uint8_t hubType) REQUIRES(mStateLock);
    void readLoop();
    void fodLoop();
    void tapLoop();
    void dozeLoop();
    bool makeEvent(const struct hf_manager_event& in, HubSensor* s, Event* out)
            REQUIRES(mStateLock);
    void convert(const struct hf_manager_event& in, std::vector<Event>* events,
                 std::vector<Event>* wakeEvents);
    void postEvents(const std::vector<Event>& events, bool wakeup);
    Event flushComplete(int32_t sensorHandle);
    void expireFlushes(std::vector<Event>* events, std::vector<Event>* wakeEvents);
    void readWakeLockQueue();
    void updateWakeLock(int32_t eventsWritten, int32_t eventsHandled);

    std::atomic_int mHubFd{-1};
    std::atomic_bool mStop{false};
    std::thread mReadThread;
    std::thread mFodThread;
    std::thread mTapThread;
    std::thread mDozeThread;
    bool mDozeWindow GUARDED_BY(mStateLock) = false;
    bool mDozeKick GUARDED_BY(mStateLock) = false;
    bool mDoze GUARDED_BY(mStateLock) = false;
    bool mDozeLight GUARDED_BY(mStateLock) = false;
    std::atomic_bool mDozeSampled{false};
    std::atomic_bool mDozeProxSampled{false};

    std::mutex mStateLock;
    std::vector<HubSensor> mSensors GUARDED_BY(mStateLock);
    // hub sensors on, with the period sent (several Android sensors can use
    // one: calibrated and uncalibrated field / rate of turn)
    std::map<uint8_t, int64_t> mHubPeriod GUARDED_BY(mStateLock);
    // and the batch latency sent with it
    std::map<uint8_t, int64_t> mHubLatency GUARDED_BY(mStateLock);
    // flushes the hub was asked for, oldest first, per hub sensor: its flush
    // event (after the flushed data) completes the front one
    struct PendingFlush {
        int32_t handle;
        int64_t at;
    };
    std::map<uint8_t, std::deque<PendingFlush>> mFlushes GUARDED_BY(mStateLock);
    // last data event per hub sensor (first events of sensors joining one)
    std::map<uint8_t, struct hf_manager_event> mHubLast GUARDED_BY(mStateLock);

    std::mutex mWriteLock;
    std::unique_ptr<AidlMessageQueue<Event, SynchronizedReadWrite>> mEventQueue
            GUARDED_BY(mWriteLock);
    EventFlag* mEventQueueFlag GUARDED_BY(mWriteLock) = nullptr;
    std::unique_ptr<AidlMessageQueue<int32_t, SynchronizedReadWrite>> mWakeLockQueue;
    std::shared_ptr<ISensorsCallback> mCallback;

    std::mutex mWakeLockLock;
    uint32_t mOutstandingWakeUpEvents GUARDED_BY(mWakeLockLock) = 0;
    int64_t mAutoReleaseWakeLockTime GUARDED_BY(mWakeLockLock) = 0;
    bool mHasWakeLock GUARDED_BY(mWakeLockLock) = false;
    std::atomic_bool mReadWakeLockQueueRun{false};
    std::thread mWakeLockThread;
};

}  // namespace aidl::android::hardware::sensors
