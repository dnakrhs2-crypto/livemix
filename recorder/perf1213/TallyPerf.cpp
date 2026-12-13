#include "Timing.h"
#include <juce_gui_extra/juce_gui_extra.h>
#include "app/RecorderSession.h"
#include "audio/RecorderAudioEngine.h"
#include "ui/TimelineView.h"
#include "playback/TimelineAudioRenderer.h"
#include "playback/VideoPlaybackEngine.h"
#include "playback/TimelineTransport.h"
#include "video/GpuColourConverter.h"
#include "support/Platform.h"
#include "storage/StorageEncoding.h"
#include "record/WavTrackWriter.h"
#include <future>
#include <iostream>
#include <thread>

namespace gocue::recorder
{
int checkSeekPixels(const PlaybackTexture&, const juce::File&);
void bindSyntheticDevice(RecorderSession&);
std::pair<TimelineTransport*, PlaybackBlockQueue*> liveOutput(RecorderSession&);
struct TimelineUxTestAccess
{
    static juce::Component& rows(TimelineView& v) { return v.rows; }
    static void rebuild(TimelineView& v) { v.rebuildPreview(); }
};
}

using namespace gocue::recorder;
using timing::Clock;
using timing::elapsed;
constexpr Sample rate=48000, duration=rate*120;

void check(const juce::Result& r)
{
    if (r.failed()) throw std::runtime_error(r.getErrorMessage().toStdString());
}
void require(bool ok,const char* what)
{
    if (!ok) throw std::runtime_error(what);
}

template<class Fn>
void measure(const std::string& name,int size,Fn fn)
{
    timing::counters={};
    auto begin=Clock::now();
    fn();
    auto wall=elapsed(begin);
    std::cout<<"row,"<<name<<","<<size<<","<<wall;
    for(auto x:timing::counters.times)std::cout<<","<<x;
    for(auto x:timing::counters.calls)std::cout<<","<<x;
    std::cout<<'\n';
}

RecorderProject project(int takes,int pieces,int mics=6)
{
    RecorderProject p;
    auto media=std::make_shared<MediaRegistry>();
    p.media=media;p.fps={60,1};
    for(int j=0;j<2+mics;++j)
    {
        Track t;t.kind=j==0?TrackKind::cam1:j==1?TrackKind::cam2:TrackKind::mic;
        t.name="Channel "+juce::String(j+1);
        if(j>=2)t.microphoneIndex=j-2;
        p.tracks.push_back(t);
    }
    for(int i=0;i<takes;++i)
    {
        Take take;take.number=i+1;take.createdAt="2026-12-13T12:00:00Z";
        take.name=juce::String::fromUTF8("테이크 ")+juce::String(i+1);
        take.placementSample=duration*i;take.logicalLength=duration;take.state=TakeState::complete;
        std::vector<LinkGroup> groups(pieces);
        for(int j=0;j<2+mics;++j)
        {
            MediaAsset a;a.kind=j<2?AssetKind::camera:AssetKind::mic;
            a.originalFormat=j<2?OriginalFormat{"H264",0,0,0,1920,1080,p.fps}:OriginalFormat{"PCM",48000,1,24};
            a.relativePath="media/"+a.assetId+(j<2?".mp4":".wav");
            a.logicalLength=duration;a.availableRanges={{0,duration}};a.contentIdentity=a.assetId;
            if(j<2)
            {
                a.sourceUnitsDenominator=800;
                (j==0?take.cam1AssetId:take.cam2AssetId)=a.assetId;
            }
            else
            {
                take.microphoneAssetIds.push_back(a.assetId);
                take.capture.physicalInputs.push_back(j-2);
            }
            media->assets.push_back(a);
            auto& t=p.tracks[j];
            for(int k=0;k<pieces;++k)
            {
                Clip c;c.trackId=t.trackId;c.assetId=a.assetId;
                c.sourceIn=k*(duration/pieces);c.timelineStartSample=take.placementSample+c.sourceIn;
                c.lengthSamples=duration/pieces;c.linkGroupId=groups[k].linkGroupId;
                groups[k].clipIds.push_back(c.clipId);
                t.clips.edit().push_back(c);
            }
        }
        p.linkGroups.insert(p.linkGroups.end(),groups.begin(),groups.end());
        media->takes.push_back(take);
    }
    check(p.validate());
    return p;
}

void timeline(const juce::File& tmp)
{
    const auto file=tmp.getChildFile("synthetic.json");
    for(int clips:{80,400,2000})
    {
        const int takes=std::min(clips/8,50);
        auto p=project(takes,clips/(takes*8));
        RecorderDocument doc;check(doc.adopt(p,file,{}));
        const auto& clip=p.tracks.front().clips.items().back();
        std::vector<Id> ids{clip.clipId};
        {
            TimelineView view(doc);view.setBounds(0,0,1600,1000);view.refresh(false,0,{});
            view.edits.clickClip(clip.clipId);
            for(auto action:{TimelineAction::move,TimelineAction::trimOut})
            {
                const bool move=action==TimelineAction::move;
                require(view.edits.beginDrag(action),"Cannot begin drag");
                for(int k=0;k<60;++k)
                {
                    const Sample pos=move?clip.timelineStartSample+800*(k+1):clip.timelineEnd()-800*(k+1);
                    measure(move?"move":"trim",clips,[&]{
                        auto* result=view.edits.dragTo(pos,false);
                        require(result,"Drag rejected");check(result->status);
                        (void)view.edits.dragNeighbourGuide();
                        TimelineUxTestAccess::rebuild(view);
                    });
                }
                view.edits.cancelDrag();
            }
        }
        for(int k=0;k<30;++k)
        {
            measure("split",clips,[&]{
                check(doc.performEdit("Split",{},[&](const RecorderProject& q){
                    return ClipEdits::split(q,ids,clip.timelineStartSample+rate*(1+k%8));
                }));
            });
            measure("undo",clips,[&]{check(doc.undo());});
        }
        if(clips!=2000)
        {
            RecorderSession session(doc);
            for(int n=0;n<6;++n)session.tick();
            for(int n=0;n<150;++n)measure("idle",takes,[&]{session.tick();});
        }
        if(clips==400)
        {
            TimelineView view(doc);view.setBounds(0,0,1600,1000);view.refresh(false,0,{});view.zoomToFit();
            PeakSnapshot peak;peak.sampleRate=48000;peak.samplesPerBin=480;peak.channels=6;
            peak.samples=duration;peak.complete=true;peak.bins.resize(12000);
            for(int i=0;i<12000;++i)for(auto& b:peak.bins[i])b={-.55f,.15f+.01f*(i%60)};
            for(auto& t:p.media->takes)
                for(int i=0;i<6;++i)view.setLoadedPeaks(t.microphoneAssetIds[i],peak,i);
            auto& rows=TimelineUxTestAccess::rows(view);
            juce::Image image(juce::Image::ARGB,rows.getWidth(),rows.getHeight(),true,juce::SoftwareImageType{});
            juce::Graphics g(image);
            for(int zoom:{1,600})
            {
                if(zoom!=1)view.zoomAt(1./zoom,0);
                rows.paint(g);
                for(int n=0;n<120;++n)
                    measure("paint",zoom,[&]{view.refresh(false,n*1600,{});rows.paint(g);});
                std::cout<<"paint-info,"<<zoom<<","<<rows.getWidth()<<","<<rows.getHeight()<<","
                         <<view.lastPaintVisitedClips<<","<<view.lastPaintWaveColumns<<std::endl;
            }
        }
        for(int i=0;i<12;++i)
        {
            auto data=p;
            auto registry=std::make_shared<MediaRegistry>(*p.media);data.media=registry;
            auto& last=registry->takes.back();last.state=TakeState::finalising;
            check(doc.adopt(data,file,{}));
            measure("finalize",clips,[&]{
                std::vector<MediaAsset> confirmed(registry->assets.end()-8,registry->assets.end());
                for(auto& a:confirmed)++a.mediaGeneration;
                check(doc.updateTakeState(last.takeId,TakeState::complete,confirmed));
            });
        }
        std::cout<<std::flush;
    }
}

void audio(const juce::File& tmp)
{
    constexpr Sample end=rate*12;
    for(int channels:{1,8})for(int block:{128,512})
    {
        std::vector<PlaybackAudioTrack> tracks;
        for(int j=0;j<channels;++j)
        {
            auto wav=std::make_shared<WavSource>();
            wav->epoch=std::make_shared<MediaEpoch>();wav->length=end;wav->trackId=newId();
            wav->chunks.push_back({tmp.getChildFile(juce::String(j)+".wav"),0,end,44,44+3*end});
            MediaIndex::validateWav(*wav);
            RenderClip c;c.lengthSamples=end;c.trackId=wav->trackId;c.clipId=newId();c.mediaGeneration=wav->generation;
            tracks.push_back({wav->trackId,false,false,{{c,wav}}});
        }
        TimelineAudioRenderer renderer(48000,block);
        renderer.setPlan(tracks,end);
        std::vector<float> l(block),r(block);
        auto name=std::to_string(channels);
        for(int n=0;n<300;++n)
            measure("mix"+name,block,[&]{renderer.renderAudio(n*block,block,l.data(),r.data());});
        for(int n=0;n<12;++n)
        {
            measure("prefill"+name,block,[&]{
                renderer.prepare(0,n+1);
                auto begin=Clock::now();
                while(!renderer.ready())
                {
                    check(renderer.status());require(elapsed(begin)<5000,"PCM prepare timeout");
                    std::this_thread::yield();
                }
            });
            if(n<11)renderer.stopWorker();
        }
        double peak=0;
        const auto origin=Clock::now();
        int misses=0;
        for(Sample at=0;at<5*rate;at+=block)
        {
            std::this_thread::sleep_until(origin+std::chrono::microseconds(at*1000000/rate));
            if(!renderer.queue().consume(at,12,l.data(),r.data(),block))++misses;
            for(auto x:l)peak=std::max(peak,std::abs(double(x)));
        }
        renderer.stopWorker();
        std::cout<<"audio-info,"<<channels<<","<<block<<","<<misses<<","<<renderer.queue().underruns()<<","<<peak<<std::endl;
        require(peak>.001,"No PCM");
    }
}

void cadence(const juce::File& tmp,VideoPlaybackEngine& engine)
{
    RecorderDocument doc;
    check(doc.adopt(project(50,1),tmp.getChildFile("paint.json"),{}));
    RecorderSession session(doc);
    TimelineView view(doc);view.setBounds(0,0,1600,1000);view.refresh(false,0,{});view.zoomToFit();
    PeakSnapshot peak;peak.sampleRate=48000;peak.samplesPerBin=480;peak.channels=6;
    peak.samples=duration;peak.complete=true;peak.bins.resize(12000);
    for(int i=0;i<12000;++i)for(auto& b:peak.bins[i])b={-.55f,.15f+.01f*(i%60)};
    for(auto& t:doc.getProject().media->takes)
        for(int i=0;i<6;++i)view.setLoadedPeaks(t.microphoneAssetIds[i],peak,i);
    auto& rows=TimelineUxTestAccess::rows(view);
    juce::Image image(juce::Image::ARGB,rows.getWidth(),rows.getHeight(),true,juce::SoftwareImageType{});
    juce::Graphics g(image);
    auto timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
    require(timer!=nullptr,"Timer");
    for(int zoom:{0,1,600})
    {
        if(zoom==600)view.zoomAt(1./zoom,0);
        rows.paint(g);
        auto gen=engine.seek(0);
        const auto start=Clock::now();
        while(!engine.ready(0,gen)){check(engine.status());require(elapsed(start)<5000,"Prefetch");}
        auto origin=Clock::now();
        double next=0,nextPaint=0,last=0;
        for(;;)
        {
            auto ms=elapsed(origin);
            if(ms<next)
            {
                LARGE_INTEGER delay;delay.QuadPart=-std::max(1LL,(long long)((next-ms)*10000));
                SetWaitableTimer(timer,&delay,0,nullptr,nullptr,FALSE);WaitForSingleObject(timer,100);
                ms=elapsed(origin);
            }
            if(ms>=6000)break;
            const Sample at=Sample(ms*48.);
            require(engine.requestFrames(at,gen),"Playback generation");
            session.tick();
            const auto paintStart=Clock::now();
            const bool painted=zoom && ms>=nextPaint;
            if(painted)
            {
                view.refresh(false,at,{});rows.paint(g);nextPaint=ms+33;
            }
            const auto paintMs=elapsed(paintStart);
            std::cout<<"tick,"<<zoom<<","<<ms<<","<<ms-last<<","<<at/800<<","<<paintMs<<","<<painted<<'\n';
            last=ms;next=ms+10;
        }
        check(engine.status());
    }
    CloseHandle(timer);
}

// Optional, read-only video clock sample after each completed request. The
// NVDEC clock can drop during the 200 ms gaps between these isolated seeks.
struct VideoClock
{
    juce::DynamicLibrary library;
    void* device=nullptr;
    using Init=int (*)();
    using Device=int (*)(unsigned,void**);
    using ClockInfo=int (*)(void*,int,unsigned*);
    Init shutdown=nullptr;
    ClockInfo info=nullptr;
    VideoClock()
    {
        if(!library.open(juce::File::getSpecialLocation(juce::File::windowsSystemDirectory).getChildFile("nvml.dll").getFullPathName()))return;
        const auto init=reinterpret_cast<Init>(library.getFunction("nvmlInit_v2"));
        const auto get=reinterpret_cast<Device>(library.getFunction("nvmlDeviceGetHandleByIndex_v2"));
        auto close=reinterpret_cast<Init>(library.getFunction("nvmlShutdown"));
        if(!init || !get || !close || init()!=0)return;
        shutdown=close;
        if(get(0,&device)==0)info=reinterpret_cast<ClockInfo>(library.getFunction("nvmlDeviceGetClockInfo"));
    }
    ~VideoClock(){if(shutdown)shutdown();}
    unsigned mhz()const
    {
        unsigned value=0;
        return info && !info(device,3,&value)?value:0; // NVML_CLOCK_VIDEO on this single NVIDIA adapter
    }
};

void indexFiles(const juce::File& tmp,bool seek)
{
    MediaIndex index;
    std::vector<PlaybackVideoClip> clips;
    for(int n=0;n<(seek?1:10);++n)
    {
        clips.clear();
        measure("index",seek?1:10,[&]{
            for(unsigned camera=0;camera<2;++camera)
            {
                auto video=index.openVideo(tmp.getChildFile(juce::String(int(camera))+".mp4"),48000);
                RenderClip c;c.clipId=newId();c.assetId=newId();c.trackId=newId();c.lengthSamples=video->length;
                c.sourceUnitsDenominator=800;c.mediaGeneration=video->generation;
                clips.push_back({c,camera,video});
            }
        });
        std::cout<<"index-info,"<<clips[0].source->packets.size()<<","<<clips[0].source->file.getSize()<<std::endl;
    }
    if(!seek)
    {
        if(tmp.getChildFile("take").isDirectory())return; // dual10 measures real mux evidence in RecorderProbe
        // Separate control for the external high-bitrate fixture. The product
        // never trusts external tables. Simulate identical mux metadata from
        // the completed scan, outside the timed interval, for a cost estimate.
        std::array<RecordedVideoPackets,2> tables;
        for(unsigned camera=0;camera<2;++camera)
        {
            const auto& source=*clips[camera].source;
            auto& table=tables[camera];
            table.track=1;table.lengthBytes=4; // single libx264 track made by measure.py
            table.file=source.file;table.fileId=source.file.getFileIdentifier();
            table.size=source.file.getSize();table.modified=source.file.getLastModificationTime();
            table.timeBaseNum=source.timeBaseNum;table.timeBaseDen=source.timeBaseDen;
            table.packets.assign(source.packets.begin(),source.packets.end());
        }
        for(int n=0;n<10;++n)
            measure("simulatedIndex",10,[&]{
                for(unsigned camera=0;camera<2;++camera)
                {
                    const auto& source=*clips[camera].source;
                    const auto opened=index.openVideo(source.file,48000,&tables[camera],source.length);
                    require(opened->reusedPackets && opened->idrs==source.idrs,"Simulated mux metadata mismatch");
                }
            });
        return;
    }
    VideoPlaybackEngine engine;engine.prepare(clips);
    const auto verify=[&](Sample target,auto gen){
        for(unsigned camera=0;camera<2;++camera)
        {
            const auto& source=*clips[camera].source;
            const auto f=engine.displaySelection(camera).frame;
            require(f && f->current(gen) && f->source.get()==&source &&
                    f->pts==source.packets[source.frameAt(target)].pts,"Wrong seek picture");
            const auto t=engine.seekTiming(camera);
            require(t.generation==gen && (t.cacheHit || (t.decode.convertedFrames==1 &&
                    t.decode.decodeOnlyFrames+1==t.decode.receivedFrames)),"Unexpected prefix conversion");
        }
    };
    VideoClock videoClock;
    for(int k=0;k<24;++k)
    {
        const Sample target=(54-2*k)*rate+(k%2?45:5)*800;
        const auto begin=Clock::now();
        const auto gen=engine.seek(target);
        while(!engine.ready(target,gen))
        {
            check(engine.status());require(elapsed(begin)<5000,"Video seek timeout");
            std::this_thread::yield();
        }
        const auto wall=elapsed(begin);
        verify(target,gen);
        auto t=engine.seekTiming(0);
        if(engine.seekTiming(1).readyQpc>t.readyQpc)t=engine.seekTiming(1);
        require(t.generation==gen,"Wrong seek generation");
        const auto toMs=[](auto ticks){return ticks*1000./qpcFrequency();};
        std::cout<<"seek-info,"<<(k%2)<<","<<wall<<","<<toMs(t.decoderEndQpc-t.decoderBeginQpc)<<","
                 <<toMs(t.decodeEndQpc-t.decodeBeginQpc)<<","<<toMs(t.decode.convertTicks)<<","
                 <<t.decode.receivedFrames<<","<<t.cacheHit<<","<<t.decode.decodeOnlyFrames<<","
                 <<t.decode.convertedFrames<<","<<toMs(t.decode.gpuCompleteQpc-t.decode.gpuSubmittedQpc)<<","
                 <<videoClock.mhz()<<std::endl;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    cadence(tmp,engine);
    int worst=0;
    for(int group=0;group<6;++group)
    {
        const auto begin=Clock::now();
        for(int i=10;i>0;--i)
        {
            engine.seek((50-6*group)*rate+i*4000);
            std::this_thread::sleep_for(std::chrono::milliseconds(8));
        }
        const auto target=(50-6*group)*rate+800;
        const auto gen=engine.seek(target);
        while(!engine.ready(target,gen)){check(engine.status());require(elapsed(begin)<5000,"Rapid seek timeout");}
        verify(target,gen);
        for(unsigned camera=0;camera<2;++camera)
            worst=std::max(worst,checkSeekPixels(*engine.displaySelection(camera).frame->texture,tmp.getChildFile("expected.yuv")));
    }
    std::cout<<"rapid-seek,6,2,"<<worst<<std::endl;
    require(worst<=2,"Reverse seek BT.709 pixel mismatch");
    engine.stop();
}

#include "Switch.inc"

struct AudioConfirmation
{
    struct { juce::File projectDirectory; juce::Uuid takeId; } config;
    struct { unsigned sampleRate=48000; } deviceSnapshot;
    std::int64_t length=0;
#include "Confirm.inc"
};

void checkHeaders(const juce::File& tmp)
{
    AudioConfirmation probe;
    probe.config.projectDirectory=tmp;
    probe.config.takeId=juce::Uuid("12345678-0000-0000-0000-000000000000");
    for(int minutes:{10,60})
    {
        probe.length=minutes*60*rate;
        for(int n=0;n<12;++n)
            measure("headers",minutes,[&]{
                for(int mic=1;mic<=8;++mic)
                {
                    MediaAsset a;a.originalFormat={"PCM",48000,1,24};
                    probe.confirmAudioAsset(a,mic,probe.length);
                    require(a.gaps.empty()&&a.chunks.size()==size_t(minutes*2),"Audio chunks missing");
                }
            });
    }
}

int main(int argc,char** argv)
{
    try
    {
        juce::ScopedJuceInitialiser_GUI juceInit;
        require(argc==3,"TallyPerf timeline|audio|index|seek|colour|switch|headers TMP");
        juce::File tmp(juce::String::fromUTF8(argv[2]));
        std::string mode=argv[1];
        if(mode=="timeline")timeline(tmp);
        else if(mode=="audio")audio(tmp);
        else if(mode=="index"||mode=="seek")indexFiles(tmp,mode=="seek");
        else if(mode=="colour")colour();
        else if(mode=="headers")checkHeaders(tmp);
        else if(mode=="switch")for(int block:{128,256,512})switchMix(tmp,block);
        else if(mode=="live")switchMix(tmp,128,true);
        else throw std::runtime_error("Unknown mode");
        return 0;
    }
    catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}
}
