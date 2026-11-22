#include "app.h"
#include <ctime>
#include <vector>

// ---------------------------------------------------------------------------
// The scheduler
//
// Everything here works in whole minutes since 1601, which is what a Windows
// SYSTEMTIME converts to and what makes "is this due yet" a comparison rather
// than a case analysis of dates rolling over. The Linux build counts from the
// same day, on the local calendar exactly as the Windows build did, so a
// document's lastFired values mean the same minute on either. It is checked
// a few times a minute rather than on a precise alarm: a router starting a
// second late is nobody's problem, and a timer that has to survive sleep,
// clock changes and the machine being off is a great deal of machinery for
// that second.
//
// An occurrence that has been and gone is not started late. If FastRoute was
// not running at nine in the morning, starting the nine o'clock session when
// it opens at three in the afternoon is not what anybody meant; that goes to
// the error log instead.
// ---------------------------------------------------------------------------

static const long long kGraceMinutes = 5;

// A stop that is owed. Kept apart from the event so a single-use event can be
// deleted the moment it fires and still be stopped afterwards.
struct PendingStop
{
    int eventId = 0;
    int sessionId = 0;
    long long at = 0;
};
static std::vector<PendingStop> g_pending;

// Days from 1970-01-01 to a date on the proleptic Gregorian calendar, which is
// the one SYSTEMTIME used. Howard Hinnant's days_from_civil.
static long long DaysFromCivil(long long y, int m, int d)
{
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static int DaysInMonth(int y, int m)
{
    static const int days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return days[m - 1];
}

// Minutes since the start of 1601-01-01 for a local date and time, or 0 for a
// date that does not exist - the same answer SystemTimeToFileTime's failure
// gave, so the callers' checks stand unchanged.
static long long MinutesAt(int year, int month, int day, int hour, int minute)
{
    if (year < 1601 || month < 1 || month > 12 || day < 1 ||
        day > DaysInMonth(year, month) || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59)
        return 0;
    static const long long epoch1601 = DaysFromCivil(1601, 1, 1);
    const long long days = DaysFromCivil(year, month, day) - epoch1601;
    return days * 24 * 60 + hour * 60 + minute;
}

static long long MinutesOf(const struct tm& t)
{
    return MinutesAt(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min);
}

static struct tm LocalNow()
{
    const time_t now = time(nullptr);
    struct tm t{};
    localtime_r(&now, &t);
    return t;
}

long long ScheduleNowMinutes()
{
    return MinutesOf(LocalNow());
}

// The minute a time of day falls on, on the same day as `like`.
static long long MinuteOnDayOf(const struct tm& like, int hour, int minute)
{
    return MinutesAt(like.tm_year + 1900, like.tm_mon + 1, like.tm_mday, hour, minute);
}

long long ScheduleDueAt(const ScheduleEvent& e, const struct tm& now)
{
    if (e.repeat == SR_ONCE)
    {
        // A date that does not exist comes back as 0, which is "never".
        return MinutesAt(e.year, e.month, e.day, e.hour, e.minute);
    }

    if (e.repeat == SR_WEEKDAYS && !(e.weekdays & (1 << now.tm_wday))) return 0;
    return MinuteOnDayOf(now, e.hour, e.minute);
}

// When the session this event started should be stopped, or 0 for never.
static long long StopAt(const ScheduleEvent& e, const struct tm& now, long long started)
{
    if (e.stopMode == SS_AFTER)
        return started + (e.afterMinutes > 0 ? e.afterMinutes : 1);

    if (e.stopMode == SS_AT_TIME)
    {
        long long at = MinuteOnDayOf(now, e.stopHour, e.stopMinute);
        // A stop time at or before the start means the following day, which is
        // how an overnight run is expressed.
        if (at <= started) at += 24 * 60;
        return at;
    }
    return 0;
}

// ---------------------------------------------------------------------------

void SchedulerTick(wxWindow* owner)
{
    const struct tm now = LocalNow();
    const long long minute = MinutesOf(now);
    if (minute == 0) return;

    bool changed = false;

    // Stops first: an event that starts a session this same minute should not
    // have last night's stop applied to it.
    for (size_t i = g_pending.size(); i-- > 0; )
    {
        if (minute < g_pending[i].at) continue;
        int sessionId = g_pending[i].sessionId;
        g_pending.erase(g_pending.begin() + (ptrdiff_t)i);
        if (SessionRunning(sessionId)) StopSession(sessionId);
    }

    for (size_t i = g_store.events.size(); i-- > 0; )
    {
        ScheduleEvent& e = g_store.events[i];
        if (!e.enabled) continue;

        const long long due = ScheduleDueAt(e, now);
        if (due == 0 || minute < due || due <= e.lastFired) continue;

        e.lastFired = due;
        changed = true;

        Session* s = g_store.ById(e.sessionId);
        if (!s)
        {
            LogError(FormatW(L"A scheduled event was due at %02d:%02d but the "
                             L"session it names has been deleted.", e.hour, e.minute));
            continue;
        }

        if (minute - due > kGraceMinutes)
        {
            LogError(FormatW(
                L"%s was due to start at %02d:%02d but FastRoute was not there to "
                L"start it, and %lld minutes is too late to be what you meant. It "
                L"has been left alone.", s->name.c_str(), e.hour, e.minute,
                minute - due));
            continue;
        }

        std::wstring err;
        if (SessionRunning(s->id) || StartSessionSilently(s->id, &err))
        {
            long long stop = StopAt(e, now, minute);
            if (stop)
            {
                PendingStop p;
                p.eventId = e.id;
                p.sessionId = s->id;
                p.at = stop;
                g_pending.push_back(p);
            }
        }
        else
        {
            LogError(FormatW(L"%s was due to start now but did not: %s",
                             s->name.c_str(),
                             err.empty() ? L"no reason given." : err.c_str()));
        }

        if (e.singleUse)
            g_store.events.erase(g_store.events.begin() + (ptrdiff_t)i);
    }

    if (changed)
    {
        std::wstring err;
        if (!g_store.Save(&err)) LogError(err);
        RefreshScheduleList();
        RefreshMainList();
    }
    (void)owner;
}

void SchedulerForget(int eventId)
{
    for (size_t i = g_pending.size(); i-- > 0; )
        if (g_pending[i].eventId == eventId)
            g_pending.erase(g_pending.begin() + (ptrdiff_t)i);
}

// A newly written event should not look like it has already missed today's
// occurrence, so it starts out having "fired" at the present minute.
void ScheduleMarkCurrent(ScheduleEvent& e)
{
    e.lastFired = ScheduleNowMinutes();
}

std::wstring ScheduleNextText(const ScheduleEvent& e)
{
    if (!e.enabled) return L"Disabled";

    const struct tm now = LocalNow();
    const long long minute = MinutesOf(now);
    const long long due = ScheduleDueAt(e, now);

    if (e.repeat == SR_ONCE && due != 0 && due <= e.lastFired) return L"Done";
    if (due != 0 && minute < due)
    {
        long long left = due - minute;
        if (left < 60) return FormatW(L"In %lld minutes", left);
        if (left < 24 * 60) return FormatW(L"In %lld hours", left / 60);
    }
    return L"Waiting";
}
