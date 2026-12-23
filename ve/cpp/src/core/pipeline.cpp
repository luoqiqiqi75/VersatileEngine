// pipeline.cpp - transient command/proc execution graph

#include "ve/core/pipeline.h"

#include <atomic>
#include <chrono>
#include <future>

#include "ve/core/log.h"

namespace ve {

struct Pipeline::Private
{
    Data* ctx_d = nullptr;
    Data* in_d = nullptr;
    Data* out_d = nullptr;

    Data* pipe_d = nullptr;

    // IDLE -> RUNNING (async) -> STOPPING (error/cancel) -> IDLE (after cleanup)
    enum State : int { IDLE, RUNNING, STOPPING };
    std::atomic<int> state = IDLE;

    // per run; fulfilled after the state returns to IDLE
    std::promise<void> finish;
    std::shared_future<void> finished;

    List<Command> commands;

    Result result;

public:
    Private() { ctx_d = new Data; }
    ~Private() { delete ctx_d; }

    void execute(std::shared_ptr<Private> self);
};

void Pipeline::Private::execute(std::shared_ptr<Private> self)
{
    if (state == RUNNING && !commands.empty()) { // continue
        const Command exec_c = commands.front();
        commands.pop_front();
        exec_c.call([self] (Command& c) {
            Result r = c.result();
            int s = RUNNING;
            if (!r.isSuccess() && self->state.compare_exchange_strong(s, STOPPING))
                self->result = std::move(r); // first stop reason wins
            self->execute(self);
        });
    } else { // stop
        if (state == STOPPING && result.isSuccess()) result.setCode(CANCELED); // stopped without a failing step
        pipe_d->trigger<FINISHED>();
        pipe_d->disconnectAll(); // must reconnect if restart
        commands.clear();
        auto done = std::move(finish);
        state = IDLE;
        done.set_value();
    }
}

Pipeline::Pipeline(const Data* ctx) : _p(std::make_shared<Private>())
{
    _p->ctx_d->copy(ctx);

    _p->ctx_d->remove("_pipe");
    _p->pipe_d = _p->ctx_d->at("_pipe");

    _p->in_d = _p->pipe_d->at("i");
    _p->out_d = _p->pipe_d->at("o");
}

Pipeline::~Pipeline() = default;

Data* Pipeline::contextData() const { return _p->ctx_d; }
Data* Pipeline::inputData() const { return _p->in_d; }
Data* Pipeline::outputData() const { return _p->out_d; }

Object* Pipeline::object() const { return _p->pipe_d; }

const Result& Pipeline::result() const { return _p->result; }

Command* Pipeline::add(Command command)
{
    if (_p->state != Private::IDLE) {
        veLogW << "<ve::pipeline> commands cannot change while running";
        return nullptr;
    }
    command.setContextDatas(contextData(), command.inputData(), command.outputData());
    _p->commands.push_back(command);
    return &_p->commands.back();
}

Command* Pipeline::addProc(Proc proc, Loop* loop)
{
    if (_p->state != Private::IDLE) {
        veLogW << "<ve::pipeline> commands cannot change while running";
        return nullptr;
    }
    Data* fac_d = _p->pipe_d->at("proc")->append();
    fac_d->set(Var::callable(std::move(proc)));
    if (loop) fac_d->set("loop", Var::ptr(loop));
    return add(Command(fac_d));
}

void Pipeline::onStarted(Object* observer, Callback cb, Loop* loop) { on<STARTED>(observer, std::move(cb), loop); }
void Pipeline::onFinished(Object* observer, Callback cb, Loop* loop) { on<FINISHED>(observer, std::move(cb), loop); }

void Pipeline::cancel() const
{
    int s = Private::RUNNING;
    _p->state.compare_exchange_strong(s, Private::STOPPING); // result set by the stop branch
}

void Pipeline::async() const
{
    int s = Private::IDLE;
    if (!_p->state.compare_exchange_strong(s, Private::RUNNING)) {
        veLogE << "<ve::pipeline> already running";
        return;
    }
    _p->finish = std::promise<void>();
    _p->finished = _p->finish.get_future().share();
    _p->result = Result::ok();
    _p->pipe_d->trigger<STARTED>();
    _p->execute(_p);
}

void Pipeline::sync(Loop* cur_l) const
{
    if (!cur_l) cur_l = loop::current();   // the loop driving this thread, if any
    async();
    const auto finished = _p->finished;
    if (!cur_l) return finished.wait();
    // keep pumping so steps bound to this loop can run; sleep only when idle
    while (finished.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (!cur_l->processEvents()) finished.wait_for(std::chrono::milliseconds(1));
    }
}

namespace pipeline {


} // namespace pipeline

} // namespace ve
