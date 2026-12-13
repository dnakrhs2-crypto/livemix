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
    AudioOutputInfo open(const AudioOutputConfig&) override {return {};}
    void start(IAudioOutputClient&) override {}
    void close() noexcept override {}
    Sample latestOutputSample() const noexcept override {return at;}
    juce::Result status() const override {return juce::Result::ok();}
    void drainTiming() override {}

    void run(TimelineTransport& transport,unsigned block)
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
        for(Sample pos=0;!halt && pos<21*rate;pos+=block)
        {
            const double scheduled=double(pos)/48;
            timer.until(scheduled);
            worstLate=std::max(worstLate,elapsed(timer.origin)-scheduled);
            BlockStamp stamp{};
            stamp.flags=samplePositionValid|latenciesValid;stamp.sampleRate=48000;stamp.numSamples=block;
            stamp.samplePosition=pos;stamp.callbackQpc=qpcNow();stamp.outputLatencySamples=2*block;
            transport.processOutput(stamp,left,right);
            if(timing::unpreparedFrames>=0)
            {
                shortBanks.push_back(timing::unpreparedFrames);
                timing::unpreparedFrames=-1;
            }
            at=pos+block;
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
    }
};

void switchMix(const juce::File& tmp,int block)
{
    auto p=project(1,1,8);
    auto registry=std::make_shared<MediaRegistry>(*p.media);p.media=registry;
    registry->takes[0].logicalLength=24*rate;
    for(int i=0;i<10;++i)
    {
        auto& a=registry->assets[i];
        if(i>=2)a.relativePath="media/"+juce::String(i-2)+".wav";
        a.mediaGeneration=1;a.logicalLength=24*rate;a.availableRanges={{0,24*rate}};
        p.tracks[i].clips.edit()[0].lengthSamples=a.logicalLength;
    }
    check(p.validate());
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
    auto worker=std::async(std::launch::async,[&]{output.run(transport,block);});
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
