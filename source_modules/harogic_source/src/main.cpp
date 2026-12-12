#include <imgui.h>
#include <module.h>
#include <gui/gui.h>
#include <gui/smgui.h>
#include <signal_path/signal_path.h>
#include <core.h>
#include <utils/optionlist.h>
#include <htra_api.h>
#include <atomic>
#include <map>

SDRPP_MOD_INFO{
    /* Name:            */ "harogic_source",
    /* Description:     */ "harogic Source Module",
    /* Author:          */ "Ryzerth",
    /* Version:         */ 0, 1, 0,
    /* Max instances    */ -1
};

#define CONCAT(a, b) ((std::string(a) + b).c_str())

class HarogicSourceModule : public ModuleManager::Instance {
public:
    HarogicSourceModule(std::string name) {
        this->name = name;

        sampleRate = 61440000.0;

        handler.ctx = this;
        handler.selectHandler = menuSelected;
        handler.deselectHandler = menuDeselected;
        handler.menuHandler = menuHandler;
        handler.startHandler = start;
        handler.stopHandler = stop;
        handler.tuneHandler = tune;
        handler.stream = &stream;

        // The device scan is deferred to the first time this source is selected:
        // each Device_Open takes ~3s, which would otherwise slow down every
        // startup even when another source is in use.

        sigpath::sourceManager.registerSource("Harogic", &handler);
    }

    ~HarogicSourceModule() {
        
    }

    void postInit() {}

    void enable() {
        enabled = true;
    }

    void disable() {
        enabled = false;
    }

    bool isEnabled() {
        return enabled;
    }

private:
    void refresh() {
        devices.clear();
        nativeRates.clear();

        // Set up the device parameters
        BootProfile_TypeDef profile = {};
        profile.PhysicalInterface = PhysicalInterface_TypeDef::USB;
        profile.DevicePowerSupply = DevicePowerSupply_TypeDef::USBPortOnly;

        // Working variables
        void* dev;
        BootInfo_TypeDef binfo;
        
        for (int i = 0; i < 128; i++) {
            // Attempt to open the device with the given ID
            int ret = Device_Open(&dev, i, &profile, &binfo);
            if (ret < 0) { break; }

            // Create serial string
            char serial[64];
            sprintf(serial, "%" PRIX64, binfo.DeviceInfo.DeviceUID);
            
            // Add the device to the list
            devices.define(serial, serial, i);

            // The device is open anyway: remember its native samplerate so
            // select() doesn't have to open it again (each open takes ~3s)
            IQS_Profile_TypeDef profile;
            IQS_ProfileDeInit(&dev, &profile);
            nativeRates[serial] = profile.NativeIQSampleRate_SPS;

            // Close the device
            Device_Close(&dev);
        }
    }

    void select(const std::string& serial) {
        // If there are no devices, give up
        if (devices.empty()) {
            selectedSerial.clear();
            return;
        }

        // If the serial was not found, select the first available serial
        if (!devices.keyExists(serial)) {
            select(devices.key(0));
            return;
        }

        // Get the menu ID
        devId = devices.keyId(serial);
        selectedDevIndex = devices.value(devId);

        // Get the native samplerate, from the refresh() scan when available
        double nativeRate;
        if (nativeRates.count(serial)) {
            nativeRate = nativeRates[serial];
        }
        else {
            // Set up the device parameters
            BootProfile_TypeDef bprofile = {};
            bprofile.PhysicalInterface = PhysicalInterface_TypeDef::USB;
            bprofile.DevicePowerSupply = DevicePowerSupply_TypeDef::USBPortOnly;

            // Working variables
            BootInfo_TypeDef binfo;

            // Attempt to open the device by ID
            void* dev;
            int ret = Device_Open(&dev, selectedDevIndex, &bprofile, &binfo);
            if (ret < 0) {
                flog::error("Could not open device: {}", ret);
                return;
            }

            // Get the default streaming parameters to query some info
            IQS_Profile_TypeDef profile;
            IQS_ProfileDeInit(&dev, &profile);
            nativeRate = profile.NativeIQSampleRate_SPS;
            nativeRates[serial] = nativeRate;

            // Close the device
            Device_Close(&dev);
        }

        // Compute all available samplerates
        samplerates.clear();
        for (int i = 0; i < 8; i++) {
            double sr = nativeRate / (double)(1 << i);
            char buf[128];
            sprintf(buf, "%.02fMHz", sr / 1e6);
            samplerates.define(1 << i, buf, sr);
        }

        // Define RX ports
        rxPorts.clear();
        rxPorts.define("external", "External", ExternalPort);
        rxPorts.define("internal", "Internal", InternalPort);
        rxPorts.define("ant", "ANT", ANT_Port);
        rxPorts.define("tr", "T/R", TR_Port);
        rxPorts.define("swr", "SWR", SWR_Port);
        rxPorts.define("int", "INT", INT_Port);

        // Define gain strategies
        gainStategies.clear();
        gainStategies.define("lowNoise", "Low Noise", LowNoisePreferred);
        gainStategies.define("highLinearity", "High Linearity", HighLinearityPreferred);

        // Define preamplifier modes
        preampModes.clear();
        preampModes.define("auto", "Auto", AutoOn);
        preampModes.define("off", "Off", ForcedOff);

        // Define LO modes
        loModes.clear();
        loModes.define("auto", "Auto", LOOpt_Auto);
        loModes.define("speed", "Speed", LOOpt_Speed);
        loModes.define("spurs", "Spurs", LOOpt_Spur);
        loModes.define("phaseNoise", "Phase Noise", LOOpt_PhaseNoise);

        // TODO: Load configuration
        sampleRate = samplerates.value(0);
        refLvl = 0;
        portId = rxPorts.valueId(ExternalPort);
        gainStratId = gainStategies.valueId(LowNoisePreferred);
        preampModeId = preampModes.valueId(AutoOn);
        ifAgc = false;
        loModeId = loModes.valueId(LOOpt_Auto);

        // Update the samplerate
        core::setInputSampleRate(sampleRate);

        // Save serial number
        selectedSerial = serial;
    }

    static void menuSelected(void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        if (!_this->scanned) {
            // Refresh devices and select first (TODO: Select from config)
            _this->refresh();
            _this->select("");
            _this->scanned = true;
        }
        core::setInputSampleRate(_this->sampleRate);
        flog::info("HarogicSourceModule '{0}': Menu Select!", _this->name);
    }

    static void menuDeselected(void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        flog::info("HarogicSourceModule '{0}': Menu Deselect!", _this->name);
    }

    static void start(void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        if (_this->running) { return; }

        // Set up the device parameters
        BootProfile_TypeDef bprofile = {};
        bprofile.PhysicalInterface = PhysicalInterface_TypeDef::USB;
        bprofile.DevicePowerSupply = DevicePowerSupply_TypeDef::USBPortAndPowerPort;

        // Working variables
        BootInfo_TypeDef binfo;

        // Attempt to open the device by ID
        int ret = Device_Open(&_this->openDev, _this->selectedDevIndex, &bprofile, &binfo);
        if (ret < 0) {
            flog::error("Could not open device: {}", ret);
            return;
        }

        // Get the decimation amount
        int dec = _this->samplerates.key(_this->samplerates.valueId(_this->sampleRate));
        flog::debug("Using decimation factor: {}", dec);

        // Decide to use either 8 or 16bit samples
        _this->sampsInt8 = (_this->sampleRate > 64e6);

        // Get the default configuration
        IQS_ProfileDeInit(&_this->openDev, &_this->profile);
        
        // Automatic configuration
        _this->profile.Atten = -1;
        _this->profile.BusTimeout_ms = 100;
        _this->profile.TriggerSource = Bus; 
        _this->profile.TriggerMode = Adaptive;
        _this->profile.DataFormat = _this->sampsInt8 ? Complex8bit : Complex16bit;

        // User selectable config
        _this->profile.CenterFreq_Hz = _this->freq;
        _this->profile.RefLevel_dBm = _this->refLvl;
        _this->profile.DecimateFactor = dec;
        _this->profile.RxPort = _this->rxPorts.value(_this->portId);
        _this->profile.GainStrategy = _this->gainStategies.value(_this->gainStratId);
        _this->profile.Preamplifier = _this->preampModes.value(_this->preampModeId);
        _this->profile.EnableIFAGC = _this->ifAgc;
        _this->profile.LOOptimization = _this->loModes.value(_this->loModeId);

        // Apply the configuration
        IQS_StreamInfo_TypeDef info;
        ret = IQS_Configuration(&_this->openDev, &_this->profile, &_this->profile, &info);
        if (ret < 0) {
            flog::error("Could not configure device: {}", ret);
            Device_Close(&_this->openDev);
            return;
        }

        // Save the stream configuration
        _this->bufferSize = info.PacketSamples;
        flog::debug("Got buffer size: {}", _this->bufferSize);

        // Start the stream
        ret = IQS_BusTriggerStart(&_this->openDev);
        if (ret < 0) {
            flog::error("Could not start stream: {}", ret);
            Device_Close(&_this->openDev);
            return;
        }

        // Start worker
        _this->run = true;
        _this->workerThread = std::thread(&HarogicSourceModule::worker, _this);
        
        _this->running = true;
        flog::info("HarogicSourceModule '{0}': Start!", _this->name);
    }

    static void stop(void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        if (!_this->running) { return; }
        _this->running = false;
        
        // Stop worker
        _this->run = false;
        _this->stream.stopWriter();
        if (_this->workerThread.joinable()) { _this->workerThread.join(); }
        _this->stream.clearWriteStop();

        // Stop the stream
        IQS_BusTriggerStop(&_this->openDev);

        // Close the device
        Device_Close(&_this->openDev);

        flog::info("HarogicSourceModule '{0}': Stop!", _this->name);
    }

    static void tune(double freq, void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        if (_this->running) {
            // Update the frequency in the configuration
            _this->profile.CenterFreq_Hz = freq;
            _this->applyProfile();
        }
        _this->freq = freq;
        flog::info("HarogicSourceModule '{0}': Tune: {1}!", _this->name, freq);
    }

    static void menuHandler(void* ctx) {
        HarogicSourceModule* _this = (HarogicSourceModule*)ctx;
        
        if (_this->running) { SmGui::BeginDisabled(); }

        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Combo(CONCAT("##_harogic_dev_sel_", _this->name), &_this->devId, _this->devices.txt)) {
            _this->select(_this->devices.key(_this->devId));
            core::setInputSampleRate(_this->sampleRate);
            // TODO: Save
        }

        // The samplerate can be changed while running: the device is reconfigured
        // in place instead of being closed and reopened (Device_Open takes ~3s).
        if (_this->running) { SmGui::EndDisabled(); }
        if (SmGui::Combo(CONCAT("##_harogic_sr_sel_", _this->name), &_this->srId, _this->samplerates.txt)) {
            _this->sampleRate = _this->samplerates.value(_this->srId);
            if (_this->running) { _this->applySampleRate(); }
            core::setInputSampleRate(_this->sampleRate);
            // TODO: Save
        }
        if (_this->running) { SmGui::BeginDisabled(); }

        SmGui::SameLine();
        SmGui::FillWidth();
        SmGui::ForceSync();
        if (SmGui::Button(CONCAT("Refresh##_harogic_refr_", _this->name))) {
            _this->refresh();
            _this->select(_this->selectedSerial);
            core::setInputSampleRate(_this->sampleRate);
        }

        if (_this->running) { SmGui::EndDisabled(); }

        SmGui::LeftLabel("RX Port");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_harogic_port_", _this->name), &_this->portId, _this->rxPorts.txt)) {
            if (_this->running) {
                _this->profile.RxPort = _this->rxPorts.value(_this->portId);
                _this->applyProfile();
            }
            // TODO: Save
        }

        SmGui::LeftLabel("LO Mode");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_lo_mode_", _this->name), &_this->loModeId, _this->loModes.txt)) {
            if (_this->running) {
                _this->profile.LOOptimization = _this->loModes.value(_this->loModeId);
                _this->applyProfile();
            }
            // TODO: Save
        }

        SmGui::LeftLabel("Gain Mode");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_harogic_gain_mode_", _this->name), &_this->gainStratId, _this->gainStategies.txt)) {
            if (_this->running) {
                _this->profile.GainStrategy = _this->gainStategies.value(_this->gainStratId);
                _this->applyProfile();
            }
            // TODO: Save
        }

        SmGui::LeftLabel("Preamp Mode");
        SmGui::FillWidth();
        if (SmGui::Combo(CONCAT("##_harogic_preamp_mode_", _this->name), &_this->preampModeId, _this->preampModes.txt)) {
            if (_this->running) {
                _this->profile.Preamplifier = _this->preampModes.value(_this->preampModeId);
                _this->applyProfile();
            }
            // TODO: Save
        }

        SmGui::LeftLabel("Reference");
        SmGui::FillWidth();
        if (SmGui::SliderInt(CONCAT("##_harogic_ref_", _this->name), &_this->refLvl, _this->minRef, _this->maxRef)) {
            if (_this->running) {
                _this->profile.RefLevel_dBm = _this->refLvl;
                _this->applyProfile();
            }
            // TODO: Save
        }

        if (SmGui::Checkbox(CONCAT("IF AGC##_harogic_if_agc_", _this->name), &_this->ifAgc)) {
            if (_this->running) {
                _this->profile.EnableIFAGC = _this->ifAgc;
                _this->applyProfile();
            }
            // TODO: Save
        }
    }

    void applyProfile() {
        // Acquire device
        std::lock_guard<std::mutex> lck(devMtx);

        // Stop the trigger before reconfiguring. Reconfiguring a running stream
        // while the device has already delivered a packet corrupts it: every
        // following read returns APIRETVAL_ERROR_BusDataError (-9). This hit
        // the tune() SDR++ sends right after start() at rates above 1.95 MS/s.
        IQS_BusTriggerStop(&openDev);

        // Configure the device
        IQS_StreamInfo_TypeDef info;
        int ret = IQS_Configuration(&openDev, &profile, &profile, &info);
        if (ret < 0) {
            flog::error("Failed to apply tuning config: {}", ret);
        }

        // Re-trigger the stream
        ret = IQS_BusTriggerStart(&openDev);
        if (ret < 0) {
            flog::error("Could not start stream: {}", ret);
        }
    }

    // Change the decimation of a running stream without closing the device
    void applySampleRate() {
        // Pause the worker so the buffer layout can change safely
        run = false;
        stream.stopWriter();
        if (workerThread.joinable()) { workerThread.join(); }
        stream.clearWriteStop();

        int dec = samplerates.key(samplerates.valueId(sampleRate));
        sampsInt8 = (sampleRate > 64e6);
        profile.DecimateFactor = dec;
        profile.DataFormat = sampsInt8 ? Complex8bit : Complex16bit;

        {
            std::lock_guard<std::mutex> lck(devMtx);
            IQS_BusTriggerStop(&openDev); // see applyProfile()
            IQS_StreamInfo_TypeDef info;
            int ret = IQS_Configuration(&openDev, &profile, &profile, &info);
            if (ret < 0) {
                flog::error("Failed to apply samplerate config: {}", ret);
            }
            else {
                bufferSize = info.PacketSamples;
            }
            ret = IQS_BusTriggerStart(&openDev);
            if (ret < 0) {
                flog::error("Could not restart stream: {}", ret);
            }
        }
        flog::info("HarogicSourceModule '{0}': Samplerate {1} (decimation {2}, buffer {3})", name, sampleRate, dec, bufferSize);

        // Resume the worker
        run = true;
        workerThread = std::thread(&HarogicSourceModule::worker, this);
    }

    void worker() {
        // Allocate sample buffer
        int realSamps = bufferSize*2;
        IQStream_TypeDef iqs;

        // Define number of buffers per swap to maintain 200 fps
        int maxBufCount = STREAM_BUFFER_SIZE / bufferSize;
        int bufCount = (sampleRate / bufferSize) / 200;
        if (bufCount <= 0) { bufCount = 1; }
        if (bufCount > maxBufCount) { bufCount = maxBufCount; }
        int count = 0;

        flog::debug("Swapping will be done {} buffers at a time", bufCount);

        // Worker loop
        while (run) {
            // Read samples
            devMtx.lock();
            int ret = IQS_GetIQStream_PM1(&openDev, &iqs);
            devMtx.unlock();
            if (ret < 0) {
                if (ret == APIRETVAL_WARNING_BusTimeOut) {
                    flog::warn("Stream timed out");
                    continue;
                }
                else if (ret <= APIRETVAL_WARNING_IFOverflow && ret >= APIRETVAL_WARNING_ADCConfigError) {
                    // Just warnings, do nothing
                }
                else {
                    flog::error("Streaming error: {}", ret);
                    break;
                }
            }

            // Convert them to floating point
            if (sampsInt8) {
                volk_8i_s32f_convert_32f((float*)&stream.writeBuf[(count++)*bufferSize], (int8_t*)iqs.AlternIQStream, 128.0f, realSamps);
            }
            else {
                volk_16i_s32f_convert_32f((float*)&stream.writeBuf[(count++)*bufferSize], (int16_t*)iqs.AlternIQStream, 32768.0f, realSamps);
            }

            // Send them off if we have enough
            if (count >= bufCount) {
                count = 0;
                if (!stream.swap(bufferSize*bufCount)) { break; }
            }
        }
    }

    std::string name;
    bool enabled = true;
    dsp::stream<dsp::complex_t> stream;
    double sampleRate;
    SourceManager::SourceHandler handler;
    bool running = false;
    double freq;

    OptionList<std::string, int> devices;
    OptionList<int, double> samplerates;
    bool scanned = false; // set once the deferred device scan has run
    std::map<std::string, double> nativeRates; // serial -> native samplerate, filled by refresh()
    OptionList<std::string, RxPort_TypeDef> rxPorts;
    OptionList<std::string, GainStrategy_TypeDef> gainStategies;
    OptionList<std::string, PreamplifierState_TypeDef> preampModes;
    OptionList<std::string, LOOptimization_TypeDef> loModes;
    int devId = 0;
    int srId = 0;
    int refLvl = -30;
    int minRef = -100;
    int maxRef = 7;
    int portId = 0;
    int gainStratId = 0;
    int preampModeId = 0;
    int loModeId = 0;
    bool ifAgc = false;
    std::string selectedSerial;
    int selectedDevIndex;

    void* openDev;
    IQS_Profile_TypeDef profile;

    int bufferSize;
    std::thread workerThread;
    std::atomic<bool> run = false;
    std::mutex devMtx;
    bool sampsInt8;
};

MOD_EXPORT void _INIT_() {
    // Nothing here
}

MOD_EXPORT ModuleManager::Instance* _CREATE_INSTANCE_(std::string name) {
    return new HarogicSourceModule(name);
}

MOD_EXPORT void _DELETE_INSTANCE_(void* instance) {
    delete (HarogicSourceModule*)instance;
}

MOD_EXPORT void _END_() {
    // Nothing here
}