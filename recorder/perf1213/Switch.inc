// A private timer paces the synthetic callback without changing the system tick.
struct Pacer
{
    HANDLE event=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    Clock::time_point origin=Clock::now();
    Pacer(){require(event!=nullptr,"Timer");}
    ~Pacer(){CloseHandle(event);}
    void until(double ms)
    {
        const auto left=ms-elapsed(origin);
        if(left<=0)return;
        LARGE_INTEGER due;due.QuadPart=-std::max(1LL,(long long)(left*10000));
        SetWaitableTimer(event,&due,0,nullptr,nullptr,FALSE);WaitForSingleObject(event,200);
    }
};

struct SyntheticOutput : IAudioOutput
{
    std::atomic<Sample> at{0};
    std::atomic<bool> halt{false};
    Sample actions[4]{};
    std::vector<float> peaks;
    AudioOutputInfo open(const AudioOutputConfig&) override {return {};}
    void start(IAudioOutputClient&) override {}
    void close() noexcept override {}
    Sample latestOutputSample() const noexcept override {return at;}
    juce::Result status() const override {return juce::Result::ok();}
    void drainTiming() override {}

    void run(TimelineTransport& transport,unsigned block,RecorderAudioEngine* device)
    {
        float left[512]{},right[512]{};
        bool heard=false;
        int missing=0;
        double worstLate=0;
        std::vector<std::pair<Sample,int>> silent;
        silent.reserve(32);
        std::vector<int> shortBanks;
        shortBanks.reserve(32);
        Pacer timer;
        int played=0,paused=0;
        if(device)peaks.reserve(24*rate/block);
        for(Sample pos=0;!halt && pos<24*rate;pos+=block)
        {
            const double scheduled=double(pos)/48;
            timer.until(scheduled);
            worstLate=std::max(worstLate,elapsed(timer.origin)-scheduled);
            BlockStamp stamp{};
            stamp.flags=samplePositionValid|latenciesValid;stamp.sampleRate=48000;stamp.numSamples=block;
            stamp.samplePosition=pos;stamp.callbackQpc=qpcNow();stamp.outputLatencySamples=2*block;
            stamp.sequence=pos/block;
            if(device)
            {
                float* outputs[]{left,right};
                device->processBlock(stamp,nullptr,0,nullptr,outputs,2);
                float peak=0;
                for(unsigned n=0;n<block;++n)peak=std::max(peak,std::abs(left[n]));
                peaks.push_back(peak);
            }
            else transport.processOutput(stamp,left,right);
            if(timing::unpreparedFrames>=0)
            {
                shortBanks.push_back(timing::unpreparedFrames);
                timing::unpreparedFrames=-1;
            }
            at=pos+block;
            if(device && transport.snapshot().state!=TransportState::playing)
            {
                if(heard)++paused; // Scrub explicitly pauses, including preparation of the new position.
                continue;
            }
            ++played;
            const bool signal=std::any_of(left,left+block,[](float x){return std::abs(x)>.00001f;});
            if(signal)
            {
                if(missing)silent.emplace_back(pos-missing,missing);
                heard=true;missing=0;
            }
            else if(heard)missing+=block;
        }
        require(heard&&!missing,"No continuous signal at end");
        for(auto [pos,len]:silent)std::cout<<"silence,"<<block<<","<<pos/48.<<","<<len/48.<<'\n';
        for(auto frames:shortBanks)std::cout<<"short-bank,"<<block<<","<<frames<<'\n';
        std::cout<<"callback,"<<block<<","<<worstLate<<","<<silent.size()<<std::endl;
        if(device)
        {
            std::cout<<"device,"<<device->deviceInfo().bufferFrames<<","<<played<<","<<paused<<","<<device->requiresDeviceReopen()<<std::endl;
            require(!device->requiresDeviceReopen() && silent.empty() && played>5000,"Device playback discontinuity");
        }
    }
};

void liveMix(const juce::File& tmp,int block,const RecorderProject& p)
{
    RecorderDocument doc;
    check(doc.adopt(p,tmp.getChildFile("live.json"),{}));
    RecorderSession session(doc);
    auto& device=session.audioEngine();
    check(device.openSynthetic(48000,block,0,2,0,2*block));
    OutputMapping stereo;stereo.left=0;stereo.right=1;check(device.setOutputMap(stereo));
    bindSyntheticDevice(session);
    session.play();
    Pacer startup;
    while(!session.showingPlayback())
    {
        session.tick();
        if(session.error.isNotEmpty())throw std::runtime_error(session.error.toStdString());
        require(elapsed(startup.origin)<5000,"Live setup");
        startup.until(elapsed(startup.origin)+5);
    }
    auto [transport,queue]=liveOutput(session);
    SyntheticOutput output;
    auto worker=std::async(std::launch::async,[&]{output.run(*transport,block,&device);});
    Pacer timer;
    int i=0;
    while(elapsed(timer.origin)<22000)
    {
        const auto now=elapsed(timer.origin);
        session.tick();
        if(session.error.isNotEmpty())throw std::runtime_error(session.error.toStdString());
        check(transport->status());
        if(i<22 && now>=6000.+700.*i)
        {
            const auto s=transport->snapshot();
            require(s.state==TransportState::playing && !s.underruns,"Playback stalled");
            const auto& q=doc.getProject();
            const auto& lane=q.tracks[2];
            const auto a=lane.clips.items().front().clipId,b=lane.clips.items().back().clipId;
            const auto edit=[&](auto fn){check(doc.performEdit("Live",{},fn));};
            const char* names[]{"mute","unmute","solo","unsolo","trimIn","trimOut","move","split","later","earlier",
                "remove","undo","redo","undo","rippleAudio","rippleAll","scrubBack","scrubForward",
                "unlink","link","linkedSplit","undoLinked"};
            std::cout<<"action,"<<names[i]<<","<<s.submittedEnd<<std::endl;
            if(i<4)output.actions[i]=output.at.load();
            if(i<=3)check(TimelineEditController(doc).setTrackListening(lane.trackId,i>1));
            if(i==4)edit([&](const auto& x){return ClipEdits::trimIn(x,{a},rate);});
            if(i==5)edit([&](const auto& x){return ClipEdits::trimOut(x,{a},22*rate);});
            if(i==6)edit([&](const auto& x){return ClipEdits::move(x,{a},rate/2);});
            if(i==7)edit([&](const auto& x){return ClipEdits::split(x,{a},12*rate);});
            if(i==8)edit([&](const auto& x){return ClipEdits::reorder(x,{a},ClipEdits::Placement::after,{b});});
            if(i==9)edit([&](const auto& x){return ClipEdits::reorder(x,{b},ClipEdits::Placement::before,{a});});
            if(i==10)edit([&](const auto& x){return ClipEdits::remove(x,{a});});
            if(i==11 || i==13)check(doc.undo());
            if(i==12)check(doc.redo());
            if(i==14)edit([&](const auto& x){return ClipEdits::rippleDeleteTracks(x,{rate,rate},{lane.trackId});});
            if(i==15)edit([&](const auto& x){return ClipEdits::rippleDeleteAll(x,{rate,rate});});
            if(i==16 || i==17)
            {
                session.scrub(rate*(i==16?2:12),true);
                session.play();
            }
            else
            {
                const auto id=[&](int t){return doc.getProject().tracks[t].clips.items().front().clipId;};
                if(i==18)edit([&](const auto& x){return ClipEdits::unlink(x,{id(3),id(4)});});
                if(i==19)edit([&](const auto& x){return ClipEdits::link(x,{id(3),id(4)});});
                if(i==20)edit([&](const auto& x){return ClipEdits::split(x,{id(0)},16*rate);});
                if(i==21)check(doc.undo());
                session.refreshPlaybackPlan();
            }
            ++i;
        }
        timer.until(now+10);
    }
    output.halt=true;worker.get();
    std::cout<<"change,"<<block<<","<<i<<","<<queue->underruns()<<","<<transport->snapshot().underruns<<std::endl;
    require(i==22 && !queue->underruns() && !transport->snapshot().underruns
        && transport->snapshot().timelineOrigin==12*rate,"Live edits or final seek failed");
    for(unsigned n=0;n<4;++n)
    {
        const float level=(n==0?450000.f:n==2?1250000.f:550000.f)/8388608.f;
        auto j=size_t(output.actions[n]/block);
        while(j<output.peaks.size() && std::abs(output.peaks[j]-level)>.0001f)++j;
        const auto delay=(Sample(j*block)-output.actions[n])/48.;
        std::cout<<"mix-delay,"<<n<<","<<delay<<std::endl;
        require(j<output.peaks.size() && delay<100,"Late or wrong live output level");
    }
}

void switchMix(const juce::File& tmp,int block,bool live=false)
{
    auto p=project(1,1,8);
    auto registry=std::make_shared<MediaRegistry>(*p.media);p.media=registry;
    registry->takes[0].logicalLength=24*rate;
    for(int i=0;i<10;++i)
    {
        auto& a=registry->assets[i];
        if(i>=2)a.relativePath="media/"+juce::String(i-2)+".wav";
        else if(live)a.relativePath="media/"+juce::String(i)+".mp4";
        a.mediaGeneration=1;a.logicalLength=24*rate;a.availableRanges={{0,24*rate}};
        p.tracks[i].clips.edit()[0].lengthSamples=a.logicalLength;
    }
    check(p.validate());
    if(live)
    {
        auto detached=ClipEdits::unlink(p,{p.tracks[2].clips.items().front().clipId});
        check(detached.status);p=std::move(detached.project);
        liveMix(tmp,block,p);
        return;
    }
    auto plan=RenderPlanCompiler::compile(p);
    TimelineAudioRenderer renderer(48000,block);
    auto bindings=[&]{
        std::vector<AudioSourceBinding> sources;
        for(int i=2;i<10;++i)
        {
            const auto& asset=registry->assets[i];
            auto wav=MediaIndex::recordedAudio(asset,tmp,48000,p.tracks[i].trackId);
            sources.push_back({asset.assetId,wavAudioSource(wav,true)});
        }
        return sources;
    };
    renderer.setPlan(plan,bindings());
    VideoPlaybackEngine video;video.prepare({}); // No camera cost is charged to the audio change.
    TimelineTransport transport(48000,qpcFrequency(),renderer.queue(),plan->timelineEnd);
    SyntheticOutput output;
    transport.seek(0);transport.play();
    auto worker=std::async(std::launch::async,[&]{output.run(transport,block,nullptr);});
    Pacer timer;
    int i=0;
    while(elapsed(timer.origin)<16500)
    {
        auto now=elapsed(timer.origin);
        transport.service(renderer,video,output,qpcNow());check(transport.status());
        if(i<12 && now>=1200.*(i+1))
        {
            require(transport.snapshot().state==TransportState::playing,"Playback did not recover");
            p.tracks[2].mute=!p.tracks[2].mute;
            ++p.editRevision;
            auto next=RenderPlanCompiler::compile(p);auto sources=bindings();
            const auto begins=Clock::now();const auto at=output.at.load();
            transport.updatePlan(renderer,next,std::move(sources),{},true,false);
            std::cout<<"mute,"<<block<<","<<at/48.<<","<<int(p.tracks[2].mute)<<","<<elapsed(begins)<<'\n';
            ++i;
        }
        timer.until(now+10);
    }
    output.halt=true;worker.get();
    std::cout<<"change,"<<block<<","<<i<<","<<renderer.queue().underruns()<<","<<transport.snapshot().underruns<<std::endl;
    transport.stop();renderer.stopWorker();video.stop();
}

void colour()
{
    auto lane=[]{
        GpuColourConverter converter(1920,1080,ColourDevice::hardware);
        VideoSurface frame;frame.prepare(1920,1080);
        std::fill(frame.nv12.begin(),frame.nv12.end(),std::uint8_t(128));
        converter.convert(frame,true,true);
        std::vector<std::pair<double,double>> data;
        Pacer timer;
        for(int n=0;n<300;++n)
        {
            timer.until(n*1000./60);
            timing::counters={};
            const auto start=Clock::now();
            converter.convert(frame,true,true);
            data.emplace_back(elapsed(start),timing::counters.times[timing::gpuMap]);
        }
        return data;
    };
    auto second=std::async(std::launch::async,lane);
    auto first=lane();auto other=second.get();
    for(auto& stream:{first,other})
        for(auto [total,map]:stream)std::cout<<"colour,"<<total<<","<<map<<'\n';
}
