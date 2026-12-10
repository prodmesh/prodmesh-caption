// Synthetic transcript source: no audio device, model, or church connection.
#include <QCoreApplication>
#include <QTimer>
#include <cstdio>
#include "api.h"
int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    ChannelSet channels; channels.resize(2);
    for (auto &c : channels.all()) c.enabled = true;
    TranscriptStore store; store.setLimits(32, 32);
    CaptionApi api; api.setSources(&store, &channels);
    api.setInfo("Synthetic input", "null", 48000);
    api.publishState(0, SttState::Degraded, "capture only");
    QString error;
    if (!api.start(0, QHostAddress::LocalHost, &error)) return 1;
    std::printf("%u\n", api.port()); std::fflush(stdout);
    QTimer tick; QObject::connect(&tick, &QTimer::timeout, [&] {
        api.publishTick(); api.publishChannels();
        for (int ch=0; ch<2; ++ch) {
            SttSegment s; s.channel=ch; s.utt=0; s.rev=1;
            s.text="Synthetic caption"; s.isFinal=false;
            api.publishSegment(store.add(s));
            s.rev=2; s.isFinal=true; api.publishSegment(store.add(s));
        }
    }); tick.start(200);
    return app.exec();
}
