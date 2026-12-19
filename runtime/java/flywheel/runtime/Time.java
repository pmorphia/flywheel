package flywheel.runtime;

import java.time.DateTimeException;
import java.time.Instant;
import java.time.LocalDateTime;
import java.time.ZoneId;
import java.time.ZoneOffset;
import java.time.ZonedDateTime;
import java.time.temporal.IsoFields;

/** The time module, with C's strftime and strptime patterns. */
public final class Time {
    private Time() {}
    private static final String[] DAYS = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    private static final String[] MONTHS = {"January", "February", "March", "April", "May", "June", "July",
        "August", "September", "October", "November", "December"};

    static ZonedDateTime at(double seconds, boolean local) {
        try {
            return Instant.ofEpochSecond((long) Math.floor(seconds)).atZone(local ? ZoneId.systemDefault() : ZoneOffset.UTC);
        } catch (DateTimeException e) {
            throw new Fail("time is out of range", "RuntimeError");
        }
    }
    private static String two(long n) {
        return n < 10 ? "0" + n : Long.toString(n);
    }
    private static String space(long n) {
        return n < 10 ? " " + n : Long.toString(n);
    }
    static String format(ZonedDateTime t, String pattern) {
        StringBuilder out = new StringBuilder();
        int weekday = t.getDayOfWeek().getValue() % 7, hour = t.getHour() % 12 == 0 ? 12 : t.getHour() % 12;
        for (int i = 0; i < pattern.length(); ++i) {
            char c = pattern.charAt(i);
            if (c != '%' || i + 1 == pattern.length()) {
                out.append(c);
                continue;
            }
            c = pattern.charAt(++i);
            if ((c == 'E' || c == 'O') && i + 1 < pattern.length())
                c = pattern.charAt(++i);
            switch (c) {
            case 'Y': out.append(t.getYear()); break;
            case 'C': out.append(two(t.getYear() / 100)); break;
            case 'y': out.append(two(Math.floorMod(t.getYear(), 100))); break;
            case 'm': out.append(two(t.getMonthValue())); break;
            case 'd': out.append(two(t.getDayOfMonth())); break;
            case 'e': out.append(space(t.getDayOfMonth())); break;
            case 'H': out.append(two(t.getHour())); break;
            case 'I': out.append(two(hour)); break;
            case 'M': out.append(two(t.getMinute())); break;
            case 'S': out.append(two(t.getSecond())); break;
            case 'j': out.append(String.format("%03d", t.getDayOfYear())); break;
            case 'p': out.append(t.getHour() < 12 ? "AM" : "PM"); break;
            case 'a': out.append(DAYS[weekday], 0, 3); break;
            case 'A': out.append(DAYS[weekday]); break;
            case 'b':
            case 'h': out.append(MONTHS[t.getMonthValue() - 1], 0, 3); break;
            case 'B': out.append(MONTHS[t.getMonthValue() - 1]); break;
            case 'u': out.append(weekday == 0 ? 7 : weekday); break;
            case 'w': out.append(weekday); break;
            case 'U': out.append(two((t.getDayOfYear() + 6 - weekday) / 7)); break;
            case 'W': out.append(two((t.getDayOfYear() + 6 - (weekday + 6) % 7) / 7)); break;
            case 'V': out.append(two(t.get(IsoFields.WEEK_OF_WEEK_BASED_YEAR))); break;
            case 'G': out.append(t.get(IsoFields.WEEK_BASED_YEAR)); break;
            case 'g': out.append(two(Math.floorMod(t.get(IsoFields.WEEK_BASED_YEAR), 100))); break;
            case 'F': out.append(format(t, "%Y-%m-%d")); break;
            case 'T':
            case 'X': out.append(format(t, "%H:%M:%S")); break;
            case 'R': out.append(format(t, "%H:%M")); break;
            case 'r': out.append(format(t, "%I:%M:%S %p")); break;
            case 'D':
            case 'x': out.append(format(t, "%m/%d/%y")); break;
            case 'c': out.append(format(t, "%a %b %e %H:%M:%S %Y")); break;
            case 's': out.append(t.toEpochSecond()); break;
            case 'n': out.append('\n'); break;
            case 't': out.append('\t'); break;
            case '%': out.append('%'); break;
            case 'z': {
                int o = t.getOffset().getTotalSeconds() / 60;
                out.append(o < 0 ? '-' : '+').append(two(Math.abs(o) / 60)).append(two(Math.abs(o) % 60));
                break;
            }
            case 'Z':
                out.append(t.getZone() == ZoneOffset.UTC ? "GMT" : java.time.format.DateTimeFormatter
                    .ofPattern("zzz", java.util.Locale.ROOT).format(t));
                break;
            default: out.append('%').append(c);
            }
        }
        return out.toString();
    }
    public static double fw_time_now() {
        Instant now = Instant.now();
        return now.getEpochSecond() + now.getNano() * 1e-9;
    }
    public static Obj fw_time_format(Frame f, double seconds, Object pattern, long local) throws Fail {
        return Core.string(f, format(at(seconds, local != 0), Core.text(pattern)));
    }

    private static final class Parser {
        final String s;
        int at, year = 1900, month, day, hour, minute, second;
        boolean pm, twelve;
        Parser(String s) {
            this.s = s;
        }
        void blank() {
            while (at < s.length() && Strings.space(s.charAt(at)))
                ++at;
        }
        int number(int digits, int low, int high) {
            blank();
            int begin = at, n = 0;
            while (at < s.length() && at - begin < digits && Text.digit(s.charAt(at)))
                n = n * 10 + s.charAt(at++) - '0';
            if (at == begin || n < low || n > high)
                throw new IllegalArgumentException();
            return n;
        }
        int name(String[] names) {
            String rest = s.substring(at).toLowerCase(java.util.Locale.ROOT);
            for (int i = 0; i < names.length; ++i) {
                String full = names[i].toLowerCase(java.util.Locale.ROOT);
                if (rest.startsWith(full.substring(0, 3))) {
                    at += rest.startsWith(full) ? full.length() : 3;
                    return i;
                }
            }
            throw new IllegalArgumentException();
        }
        void parse(String pattern) {
            for (int i = 0; i < pattern.length(); ++i) {
                char c = pattern.charAt(i);
                if (Strings.space(c)) {
                    blank();
                    continue;
                }
                if (c != '%' || i + 1 == pattern.length()) {
                    if (at >= s.length() || s.charAt(at++) != c)
                        throw new IllegalArgumentException();
                    continue;
                }
                c = pattern.charAt(++i);
                if ((c == 'E' || c == 'O') && i + 1 < pattern.length())
                    c = pattern.charAt(++i);
                switch (c) {
                case 'Y': year = number(4, 0, 9999); break;
                case 'y': {
                    int y = number(2, 0, 99);
                    year = y < 69 ? 2000 + y : 1900 + y;
                    break;
                }
                case 'm': month = number(2, 1, 12) - 1; break;
                case 'd':
                case 'e': day = number(2, 1, 31); break;
                case 'H': hour = number(2, 0, 23); break;
                case 'I': hour = number(2, 1, 12) % 12; twelve = true; break;
                case 'M': minute = number(2, 0, 59); break;
                case 'S': second = number(2, 0, 60); break;
                case 'j': number(3, 1, 366); break;
                case 'a':
                case 'A': name(DAYS); break;
                case 'b':
                case 'B':
                case 'h': month = name(MONTHS); break;
                case 'p': {
                    String half = s.substring(at, Math.min(at + 2, s.length())).toUpperCase(java.util.Locale.ROOT);
                    if (!half.equals("AM") && !half.equals("PM"))
                        throw new IllegalArgumentException();
                    pm = half.equals("PM");
                    at += 2;
                    break;
                }
                case 'F': parse("%Y-%m-%d"); break;
                case 'T': parse("%H:%M:%S"); break;
                case 'R': parse("%H:%M"); break;
                case 'D': parse("%m/%d/%y"); break;
                case 'n':
                case 't': blank(); break;
                case '%':
                    if (at >= s.length() || s.charAt(at++) != '%')
                        throw new IllegalArgumentException();
                    break;
                default: throw new IllegalArgumentException();
                }
            }
        }
    }
    public static double fw_time_parse(Object text, Object pattern) throws Fail {
        var p = new Parser(Core.text(text));
        try {
            p.parse(Core.text(pattern));
        } catch (IllegalArgumentException | IndexOutOfBoundsException e) {
            throw new Fail("'" + p.s + "' does not match time pattern '" + Core.text(pattern) + "'", "RuntimeError");
        }
        return seconds(p.year, p.month, p.day, p.twelve && p.pm ? p.hour + 12 : p.hour, p.minute, p.second);
    }
    /** As timegm: values past their range carry into the next unit. */
    private static double seconds(long year, long month, long day, long hour, long minute, long second) {
        try {
            return LocalDateTime.of((int) year, 1, 1, 0, 0).plusMonths(month).plusDays(day - 1).plusHours(hour)
                .plusMinutes(minute).plusSeconds(second).toEpochSecond(ZoneOffset.UTC);
        } catch (DateTimeException e) {
            throw new Fail("date is out of range", "RuntimeError");
        }
    }
    public static double fw_time_from_date(long year, long month, long day, long hour, long minute, double second) throws Fail {
        if (month < 1 || month > 12 || day < 1 || day > 31)
            throw new Fail("invalid calendar date", "RuntimeError");
        return seconds(year, month - 1, day, hour, minute, 0) + second;
    }
    public static Obj fw_time_date(Frame f, double seconds, long local) throws Fail {
        var t = at(seconds, local != 0);
        Node out = Core.instance(f, "time.datetime", "year,month,day,hour,minute,second,weekday,yearday");
        for (long n : new long[] {t.getYear(), t.getMonthValue(), t.getDayOfMonth(), t.getHour(), t.getMinute(),
                                  t.getSecond(), t.getDayOfWeek().getValue() % 7, t.getDayOfYear()})
            out.slots.add(Slot.of(n));
        return out;
    }
}
