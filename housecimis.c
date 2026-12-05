/* HouseCIMIS - A simple home web service to estimate an index from CIMIS.
 *
 * Copyright 2020, Pascal Martin
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 * housecimis.c - Calculate a watering index from the CIMIS ETo data.
 *
 * This application periodically queries the California Irrigation Management
 * Information System (CIMIS) web site for irrigation data.
 *
 * Two items are queried: the daily ET0 ("eto") and the daily precipitation.
 * The ET0 represents water losses, the precipitation represents water gains.
 *
 * Note: the geospatial interface does not provide precipitation data,
 * so the logic detailed below only applies to the station API (for now).
 *
 * One issue is that not all precipitation represent gains: light rains
 * evaporate quickly before penetrating the soil, while heavy rains cause
 * runoffs (not all water penetrate the soil). There is no perfect formulas:
 * the effective rain depends on many parameters (type of soil, slope, etc.).
 *
 * This application uses a tiered approach derived from texasset.tamu.edu:
 * - Rain amount below 0.1 in: contributes 0.
 * - Rain amount between 0.1 in and 1 in: contributes fully.
 * - Rain amount between 1 in and 2 in: contributes 2/3.
 * - Rain amount between 2 in and 3 in: contributes 1/3.
 * - Rain amount above 3 in: contributes 0.
 *
 * For example:
 * - rain 0.05 in: effective rain is 0.
 * - rain 0.7 in: effective rain is 0.7 - 0.1 = 0.6 in.
 * - rain 1.5 in: effective rain is 2/3 * 0.5 + 1 - 0.1 = 0.3 + 0.9 = 1.2 in.
 * - rain 2.5 in: effective rain is 1/3 * 0.5 + 2/3 * 1 + 1 - 0.1 = 1.73 in.
 * - rain above 3 in: effective rain is 1/3 * 1 + 2/3 * 1 + 1 - 0.1 = 1.9 in.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <math.h>
#include <time.h>

#include "echttp.h"
#include "echttp_libc.h"
#include "echttp_static.h"
#include "echttp_json.h"
#include "echttp_xml.h"
#include "houseportalclient.h"

#include "housediscover.h"
#include "houselog.h"
#include "houselocation.h"
#include "houselog_sensor.h"

static int Debug = 0;

#define DEBUG if (Debug) printf

struct GeoLocation {
   double latitude;
   double longitude;
   int    valid;
};

// Configuration items (from command line only, small or confidential data)..
//
static const char *CIMISAppKey;
static char   CIMISStationName[127];
static int    CIMISStation = 0;
static struct GeoLocation CIMISLocation = {0.0, 0.0, 0};
static int    Et0ReferenceDaily = 21; // Max daily value at Long Beach, CA in August 2024.

static int    Et0ReferenceWeekly = 0;
static int    Et0ReferenceMonthly = 0;

static int   *Et0Reference = 0;

// Data from CIMIS
//
#define ONE_DAY 86400
#define CIMIS_SHELFLIFE (5 * ONE_DAY) // Keep the data up to 5 days.

static int    Et0Daily = 0;
static int    AccumulatedEt0Weekly = 0;
static int    AccumulatedEt0Monthly = 0;

static int   *Et0Accumulated = 0;

static int    RainPresent = 0;
static int    RainDaily = 0;
static int    AccumulatedRainWeekly = 0;
static int    AccumulatedRainMonthly = 0;

static int   *RainAccumulated = 0;

struct CimisHistory {
   char date[16];
   int et0;
   int rain;
   int loss;
};

static struct CimisHistory NoHistory = {{0}, 0, 0, 0};

static struct CimisHistory Weekly[7];
static struct CimisHistory Monthly[32];

static int    CIMISIndexDaily = 0;
static int    CIMISIndexWeekly = 0;
static int    CIMISIndexMonthly = 0;

static int    CIMISAvailability = 1; // 1 AM. Spatial eto is available later
static int    CIMISPriority = 9;
static char   CIMISError[256] = "";
static time_t CIMISUpdate = 0;
static time_t CIMISReceived = 0;
static time_t CIMISQueried = 0;

#define MAX_CIMIS_REQUEST_PER_DAY   16
static int    TodayRequestCount = 0;
static int    TodayLimitLogged = 0;
static int    Today = 0; // year* 10000 + month*100 + day.

static const char CIMISUrl[] = "https://et.water.ca.gov";
static const char CIMISStationEndPoint[] = "/StationWeb/GetDataByStationNumber";
static const char CIMISSpatialEndPoint[] = "/SpatialWeb/GetDataBySpatialCoordinates";

static const char *CIMISIndexType = "Weekly";
static int   *CIMISIndex = &CIMISIndexWeekly;

static char JsonBuffer[65537];
static char JsonPool[65537];

static int LastMonthLastDay = 31;
static int ThisMonthLastDay = 31;

static void housecimis_select_index (const char *value) {
    if (!strcasecmp ("daily", value)) {
        CIMISIndexType = "Daily";
        CIMISIndex = &CIMISIndexDaily;
        Et0Reference = &Et0ReferenceDaily;
        Et0Accumulated = &Et0Daily;
        RainAccumulated = &RainDaily;
    } else if (!strcasecmp ("weekly", value)) {
        CIMISIndexType = "Weekly";
        CIMISIndex = &CIMISIndexWeekly;
        Et0Reference = &Et0ReferenceWeekly;
        Et0Accumulated = &AccumulatedEt0Weekly;
        RainAccumulated = &AccumulatedRainWeekly;
    } else if (!strcasecmp ("monthly", value)) {
        CIMISIndexType = "Monthly";
        CIMISIndex = &CIMISIndexMonthly;
        Et0Reference = &Et0ReferenceMonthly;
        Et0Accumulated = &AccumulatedEt0Monthly;
        RainAccumulated = &AccumulatedRainMonthly;
    }
}

static ParserContext housecimis_header (ParserToken *token,
                                        int size, int *top) {

    static char host[256] = {0};
    if (host[0] == 0) gethostname (host, sizeof(host));

    ParserContext context =
        echttp_json_start (token, size, JsonPool, sizeof(JsonPool));

    int root = echttp_json_add_object (context, 0, 0);
    echttp_json_add_string (context, root, "host", host);
    echttp_json_add_string (context, root, "proxy", houseportal_server());
    echttp_json_add_integer (context, root, "timestamp", (long long)time(0));
    *top = echttp_json_add_object (context, root, "waterindex");

    return context;
}

static void housecimis_statusinfo (ParserContext context, int top) {

    int container = echttp_json_add_object (context, top, "status");
    echttp_json_add_string (context, container, "name", CIMISStationName);
    echttp_json_add_string (context, container, "type", CIMISIndexType);
    echttp_json_add_string (context, container, "origin", CIMISUrl);
    if (CIMISError[0]) {
        echttp_json_add_string (context, container, "error", CIMISError);
    }
    if (CIMISReceived > time(0) - CIMIS_SHELFLIFE) {
       echttp_json_add_integer (context, container, "index", *CIMISIndex);
       echttp_json_add_integer (context, container, "received", (long)CIMISReceived);
       echttp_json_add_integer (context, container, "updated", (long)CIMISUpdate);
       echttp_json_add_integer (context, container, "priority", (long)CIMISPriority);
       echttp_json_add_integer (context, container, "et0", (long)(*Et0Accumulated));
       echttp_json_add_integer (context, container, "et0Reference", (long)(*Et0Reference));
       if (RainPresent)
           echttp_json_add_integer (context, container, "rain", (long)(*RainAccumulated));
    }
}

static const char *housecimis_status (const char *method, const char *uri,
                                      const char *data, int length) {

    int top;
    ParserToken token[128];
    ParserContext context = housecimis_header (token, 128, &top);

    housecimis_statusinfo (context, top);

    const char *error =
        echttp_json_export (context, JsonBuffer, sizeof(JsonBuffer));
    if (error) {
        echttp_error (500, error);
        return "";
    }
    echttp_content_type_json ();
    return JsonBuffer;
}

static const char *housecimis_history (const char *method, const char *uri,
                                       const char *data, int length) {

    int top;
    ParserToken token[1024];
    ParserContext context = housecimis_header (token, 1024, &top);

    housecimis_statusinfo (context, top);

    int container = echttp_json_add_array (context, top, "history");
    int i;
    for (i = ThisMonthLastDay+1; i <= LastMonthLastDay; ++i) {
        if (Monthly[i].date[0] == 0) continue;
        int day = echttp_json_add_object (context, container, 0);
        echttp_json_add_string (context, day, "date", Monthly[i].date);
        echttp_json_add_integer (context, day, "et0", Monthly[i].et0);
        if (RainPresent)
            echttp_json_add_integer (context, day, "rain", Monthly[i].rain);
        echttp_json_add_integer (context, day, "loss", Monthly[i].loss);
    }
    for (i = 1; i <= ThisMonthLastDay; ++i) {
        if (Monthly[i].date[0] == 0) continue;
        int day = echttp_json_add_object (context, container, 0);
        echttp_json_add_string (context, day, "date", Monthly[i].date);
        echttp_json_add_integer (context, day, "et0", Monthly[i].et0);
        if (RainPresent)
            echttp_json_add_integer (context, day, "rain", Monthly[i].rain);
        echttp_json_add_integer (context, day, "loss", Monthly[i].loss);
    }

    const char *error =
        echttp_json_export (context, JsonBuffer, sizeof(JsonBuffer));
    if (error) {
        echttp_error (500, error);
        return "";
    }
    echttp_content_type_json ();
    return JsonBuffer;
}

static const char *housecimis_refresh (const char *method, const char *uri,
                                       const char *data, int length) {

    // Reset counters and timestamps to force new queries.
    CIMISQueried = 0;
    TodayRequestCount = 0;

    return housecimis_status (method, uri, data, length);
}

static int housecimis_convert (const char *input) {
    return lrint(atof(input) * 100);
}

static int housecimis_effective (int precipitation) {

    int effective = 0;
    if (precipitation > 300) precipitation = 300;
    if (precipitation > 200) {
        effective += (precipitation - 200) / 3;
        precipitation = 200;
    }
    if (precipitation > 100) {
        effective += ((precipitation - 100) * 2) / 3;
        precipitation = 100;
    }
    if (precipitation > 10)
        effective += (precipitation - 10);
    return effective;
}

static void housecimis_calculate (int loss) {

    CIMISIndexDaily = (100 * loss) / Et0ReferenceDaily;

    AccumulatedEt0Weekly = 0;
    AccumulatedRainWeekly = 0;
    loss = 0;

    int i;
    for (i = 0; i < 7; ++i) {
        AccumulatedEt0Weekly += Weekly[i].et0;
        AccumulatedRainWeekly += Weekly[i].rain;
        loss += Weekly[i].loss;
    }
    if (loss < 0) loss = 0;
    CIMISIndexWeekly = (100 * loss) / Et0ReferenceWeekly;

    AccumulatedEt0Monthly = 0;
    AccumulatedRainMonthly = 0;
    loss = 0;

    for (i = 1; i < 32; ++i) {
        AccumulatedEt0Monthly += Monthly[i].et0;
        AccumulatedRainMonthly += Monthly[i].rain;
        loss += Monthly[i].loss;
    }
    if (loss < 0) loss = 0;
    Et0ReferenceMonthly = LastMonthLastDay * Et0ReferenceDaily;
    CIMISIndexMonthly = (100 * loss) / Et0ReferenceMonthly;
}

static const char *housecimis_rain (const char *method, const char *uri,
                                    const char *data, int length) {

    const char *amount = echttp_parameter_get("amount");
    if (!amount) {
        echttp_error (400, "Missing amount parameter");
        return "";
    }

    time_t raintime = time(0) - ONE_DAY;
    struct tm local = *localtime (&raintime);

    int rain = atoi (amount);
    int effective = housecimis_effective (rain);

    struct CimisHistory *day = Weekly + local.tm_wday;
    if (rain != day->rain) {
        day->loss = day->et0 - effective;
        day->rain = rain;
    }

    day = Monthly + local.tm_mday;
    if (rain != day->rain) {
        day->loss = day->et0 - effective;
        day->rain = rain;
    }

    RainPresent = 1; // Even if manual.
    housecimis_calculate (day->loss);

    return housecimis_history (method, uri, data, length);
}

static const char *housecimis_set (const char *method, const char *uri,
                                   const char *data, int length) {

    const char *value = echttp_parameter_get("index");
    if (value) {
        housecimis_select_index (value);
    }
    return housecimis_status (method, uri, data, length);
}

static void housecimis_response
                (void *origin, int status, char *data, int length) {

    ParserToken tokens[8000];
    int count = 8000;
    int i;

    status = echttp_redirected("GET");
    if (!status) {
        echttp_submit (0, 0, housecimis_response, origin);
        return;
    }

    if (!ECHTTP_SUCCESS(status)) {
        snprintf (CIMISError, sizeof(CIMISError), "HTTP %d (%s) ON %s%s",
                  status, echttp_reason(), CIMISUrl, (const char *)origin);
        goto bad_data;
    }

    if (!data || !length) {
        snprintf (CIMISError, sizeof(CIMISError), "NO DATA");
        goto bad_data;
    }
    DEBUG ("Response: %s\n", data);

    // When CIMIS rejects a request, it may return an HTTP body
    // that provides a support ID to call the CIMIS support with.
    // Warning: CIMIS logs are erased after a day or two, so the
    // ID's lifetime is very short.
    //
    const char *content = echttp_attribute_get ("Content-Type");
    if ((!content) || (!strstr (content, "application/json"))) {
        snprintf (CIMISError, sizeof(CIMISError), "CONTENT IS NOT JSON");
        char *supportid = strstr (data, "Your support ID is: ");
        if (supportid) {
            supportid = strchr (supportid, ':') + 2; // Skip ": ".
            char *endid = strchr (supportid, '<');
            if (endid) {
                *endid = 0;
                snprintf (CIMISError, sizeof(CIMISError),
                          "REQUEST REJECTED, SUPPORT ID %s", supportid);
            }
        }
        // Make it an event because of the support ID.
        houselog_event ("INDEX", CIMISStationName, "ERROR", "%s", CIMISError);
        return;
    }

    const char *error = echttp_json_parse (data, tokens, &count);
    if (error) {
        snprintf (CIMISError, sizeof(CIMISError),
                  "JSON SYNTAX ERROR: %s", error);
        goto bad_data;
    }

    if (count <= 0) {
        snprintf (CIMISError, sizeof(CIMISError), "NO JSON DATA");
        goto bad_data;
    }

    int records = echttp_json_search (tokens, ".Data.Providers[0].Records");
    if (records <= 0) {
        snprintf (CIMISError, sizeof(CIMISError), "NO RECORDS");
        goto bad_data;
    }
    int n = tokens[records].length;
    if (n < 1) {
        snprintf (CIMISError, sizeof(CIMISError), "EMPTY RECORD LIST");
        goto bad_data;
    }
    if (n > 31) {
        snprintf (CIMISError, sizeof(CIMISError),
                  "RECORD LIST TOO LONG (%d)", n);
        goto bad_data;
    }

    int innerlist[32];
    error = echttp_json_enumerate (tokens+records, innerlist, 32);
    if (error) {
        snprintf (CIMISError, sizeof(CIMISError), error);
        goto bad_data;
    }

    int loss;
    int item;
    for (item = 0; item < n; ++item) {

        ParserToken *inner = tokens + records + innerlist[item];

        int index = echttp_json_search (inner, ".Date");
        if (index <= 0) {
            snprintf (CIMISError, sizeof(CIMISError), "NO DATE");
            goto bad_data;
        }
        struct tm recordDate;
        const char *p = strptime (inner[index].value.string,
                                  "%Y-%m-%d", &recordDate);
        if ((!p) || (p[0] != 0)) {
            snprintf (CIMISError, sizeof(CIMISError),
                      "BAD DATE %s", inner[index].value.string);
            goto bad_data;
        }

        index = echttp_json_search (inner, ".DayAsceEto.Value");
        if (index <= 0) {
            snprintf (CIMISError, sizeof(CIMISError), "NO DAILY ET0 FOUND");
            goto bad_data;
        }
        int et0 = housecimis_convert (inner[index].value.string);

        int rain = 0;
        index = echttp_json_search (inner, ".DayPrecip.Value");
        if (index <= 0) {
            DEBUG ("No precipitation data\n");
        } else {
            RainPresent = 1;
            rain = housecimis_convert (inner[index].value.string);
        }

        int effective = housecimis_effective (rain);
        loss = et0 - effective;

        // Record this new data
        //
        char ascii[64];
        snprintf (ascii, sizeof(ascii), "%d/%d/%d",
                  1900+recordDate.tm_year,
                  1+recordDate.tm_mon,
                  recordDate.tm_mday);

        strtcpy (Weekly[recordDate.tm_wday].date,
                 ascii, sizeof(Weekly[0].date));
        Weekly[recordDate.tm_wday].et0 = et0;
        Weekly[recordDate.tm_wday].rain = rain;
        Weekly[recordDate.tm_wday].loss = loss;

        strtcpy (Monthly[recordDate.tm_mday].date,
                 ascii, sizeof(Monthly[0].date));
        Monthly[recordDate.tm_mday].et0 = et0;
        Monthly[recordDate.tm_mday].rain = rain;
        Monthly[recordDate.tm_mday].loss = loss;

        // Some months have less than 31 days: when a new month starts,
        // reset whatever days might be missing for the upcoming month.
        if (recordDate.tm_mday < ThisMonthLastDay) {
            for (i = 31; i > ThisMonthLastDay; --i) Monthly[i] = NoHistory;
            LastMonthLastDay = ThisMonthLastDay;
        }
        ThisMonthLastDay = recordDate.tm_mday;

        // Only the last values gets used.
        RainDaily = rain;
        Et0Daily = et0;
    }

    housecimis_calculate (loss); // Calculate our three indexes.

    if (CIMISError[0]) { // This clears a previous error
        houselog_trace (HOUSE_INFO, CIMISStationName,
                        "HTTP %d %s", status, echttp_reason());
    }
    CIMISError[0] = 0;

    time_t now = time(0);
    struct tm local = *localtime (&now);
    CIMISUpdate = now - (local.tm_hour * 3600)
                      - (local.tm_min * 60)
                      - local.tm_sec; // Beginning of day.
    CIMISReceived = now;

    CIMISQueried = 0; // Query complete.
    DEBUG ("Success.\n");
    houselog_event ("INDEX", CIMISStationName, "NEW",
                    "INDEX %d%% (DAILY) %d%% (WEEKLY) %d%% (MONTHLY)", 
                    CIMISIndexDaily, CIMISIndexWeekly, CIMISIndexMonthly);
    struct timeval timestamp;
    timestamp.tv_sec = CIMISUpdate;
    timestamp.tv_usec = 0;

    char ascii[16];
    snprintf (ascii, sizeof(ascii), "%d.%02d", Et0Daily/100, Et0Daily%100);
    houselog_sensor_data (&timestamp, CIMISStationName, "et0.daily", ascii, "In");

    houselog_sensor_numeric (&timestamp, CIMISStationName, "index.daily", CIMISIndexDaily, "%");
    houselog_sensor_numeric (&timestamp, CIMISStationName, "index.weekly", CIMISIndexWeekly, "%");
    houselog_sensor_numeric (&timestamp, CIMISStationName, "index.monthly", CIMISIndexMonthly, "%");

    if (RainPresent) {
        houselog_sensor_numeric (&timestamp, CIMISStationName, "rain.daily", RainDaily, "%");
        houselog_sensor_numeric (&timestamp, CIMISStationName, "rain.weekly", AccumulatedRainWeekly, "%");
        houselog_sensor_numeric (&timestamp, CIMISStationName, "rain.monthly", AccumulatedRainMonthly, "%");
    }

    houselog_sensor_flush();
    return;

bad_data:
    DEBUG ("Error: %s\n", CIMISError);
    houselog_trace (HOUSE_FAILURE, CIMISStationName, "%s", CIMISError);
}

static void housecimis_background (int fd, int mode) {

    static time_t LastCall = 0;

    time_t now = time(0);
    if (now == LastCall) return;

    houseportal_background (now);
    housediscover (now);
    houselog_background (now);
    houselog_sensor_background (now);
    houselocation_background (now);

    if (now < LastCall + 10) return; // Limit CPU usage.
    LastCall = now;

    if (CIMISQueried) {
        // Note that CIMISQueried is only reset on success:
        // the conditions below are used in case of a repeated error.
        // Use an incremental backoff method for retry.
        int acceleration = TodayRequestCount / 4;
        int delay = 300 * TodayRequestCount * (1 + acceleration);
        if (now < CIMISQueried + delay) return; // Do not retry too often.
    }

    // There is no point getting the eto more than once a day.
    // This should also protect against running a query too early.
    time_t yesterday = now - ONE_DAY;
    if (yesterday < CIMISUpdate + (CIMISAvailability * 3600)) return;

    // Ask no sooner than 1 (or 5) AM: give CIMIS enough time for computing
    // their daily average Et0.
    // No matter what happened, limit the number of requests per day.
    // This applies even when the CIMIS site returns errors.
    // This is independent from the CIMIS response to make this mechanism
    // simple and robust (hopefully).
    //
    struct tm local = *localtime (&now);
    if (local.tm_hour < CIMISAvailability) return; // Not too soon.
    int year = 1900 + local.tm_year;
    int month = 1 + local.tm_mon;
    int today = (year * 10000) + (month * 100) + local.tm_mday;
    if (today != Today) {
        TodayRequestCount = 0;
        TodayLimitLogged = 0;
        Today = today;
    } else if (TodayRequestCount > MAX_CIMIS_REQUEST_PER_DAY) {
        if (!TodayLimitLogged) {
            TodayLimitLogged = 1;
            houselog_event ("INDEX", CIMISStationName, "SUSPEND",
                            "DAILY LIMIT OF %d REACHED: %s",
                            MAX_CIMIS_REQUEST_PER_DAY, CIMISError);
        }
        return;
    }

    // Everything is OK, build and issue the HTTP request.
    // This software needs yesterday's eto: an eto is only available
    // once the day is over.
    //
    struct tm last = *localtime (&yesterday);
    year = 1900 + last.tm_year;
    month = 1 + last.tm_mon;

    struct tm first = last;
    if (CIMISUpdate < yesterday - ONE_DAY) {
        time_t oldest = yesterday - (30 * ONE_DAY);
        if (CIMISUpdate > oldest) oldest = CIMISUpdate;
        first = *localtime (&oldest);
    }
    int firstyear = 1900 + first.tm_year;
    int firstmonth = 1 + first.tm_mon;

    char url[1024];
    const char *endpoint = "(none)";
    if (CIMISStation > 0) {

        endpoint = CIMISStationEndPoint;
        snprintf (url, sizeof(url), "%s%s?stationNbrs=%d&startDate=%04d-%02d-%02d&endDate=%04d-%02d-%02d&isHourly=false&unitOfMeasure=E&dataItems=day-asce-eto,day-precip",
                  CIMISUrl, endpoint, CIMISStation,
                  firstyear, firstmonth, first.tm_mday,
                  year, month, last.tm_mday);

    } else if (CIMISLocation.valid) {

        endpoint = CIMISSpatialEndPoint;
        snprintf (url, sizeof(url), "%s%s?coordinates=lat=%1.4f,lng=%1.4f&startDate=%04d-%02d-%02d&endDate=%04d-%02d-%02d&isHourly=false&unitOfMeasure=E&dataItems=day-asce-eto",
                  CIMISUrl, endpoint,
                  CIMISLocation.latitude, CIMISLocation.longitude,
                  firstyear, firstmonth, first.tm_mday,
                  year, month, last.tm_mday);

    } else if (houselocation_ready()) {

        endpoint = CIMISSpatialEndPoint;
        snprintf (url, sizeof(url), "%s%s?coordinates=lat=%1.4f,lng=%1.4f&startDate=%04d-%02d-%02d&endDate=%04d-%02d-%02d&isHourly=false&unitOfMeasure=E&dataItems=day-asce-eto",  // no CIMIS precipitation data in the spatial API.
                  CIMISUrl, endpoint,
                  houselocation_lat(), houselocation_long(),
                  firstyear, firstmonth, first.tm_mday,
                  year, month, last.tm_mday);

    } else {
       return; // No location known yet, wait for one before asking.
    }

    CIMISQueried = now; // Even if the connection fails: delay next attempts

    const char *error = echttp_client ("GET", url);
    if (error) {
        snprintf (CIMISError, sizeof(CIMISError),
                  "HTTP CONNECTION ERROR: %s", error);
        houselog_trace (HOUSE_FAILURE, CIMISStationName, "%s", CIMISError);
        return;
    }
    TodayRequestCount += 1; // Only if the query was effectively sent
    DEBUG ("Query: %s\n", url);

    echttp_attribute_set ("Ocp-Apim-Subscription-Key", CIMISAppKey);
    echttp_attribute_set ("Accept", "application/json");

    echttp_submit (0, 0, housecimis_response, (void *)endpoint);
    houselog_trace (HOUSE_INFO, CIMISStationName,
                    "HTTP REQUEST ISSUED TO %s%s", CIMISUrl, endpoint);
}

int main (int argc, const char **argv) {

    // These strange statements are to make sure that fds 0 to 2 are
    // reserved, since this application might output some errors.
    // 3 descriptors are wasted if 0, 1 and 2 are already open. No big deal.
    //
    open ("/dev/null", O_RDONLY);
    dup(open ("/dev/null", O_WRONLY));

    housecimis_select_index ("weekly");
    houselocation_initialize (argc, argv);
    houselocation_enable (0); // Unless the -location=STRING option is used..

    int i;
    const char *value;
    for (i = 1; i < argc; ++i) {
        if (echttp_option_match ("-priority=", argv[i], &value)) {

            CIMISPriority = atoi(value);
            if (CIMISPriority < 0) CIMISPriority = 0;

        } else if (echttp_option_match ("-key=", argv[i], &value)) {

            CIMISAppKey = value;

        } else if (echttp_option_match ("-station=", argv[i], &value)) {

            const char *sep = strchr (value, ':');
            if (sep)
                snprintf (CIMISStationName, sizeof(CIMISStationName), sep+1);
            else
                snprintf (CIMISStationName, sizeof(CIMISStationName),
                          "cimis.%s", value); // No name, use station ID.
            CIMISStation = atoi(value);

        } else if (echttp_option_match ("-location=", argv[i], &value)) {

            const char *sep = strchr (value, ',');
            if (sep) {
                CIMISLocation.latitude = atof (value);
                CIMISLocation.longitude = atof (sep+1);
                CIMISLocation.valid = 1;

                sep = strchr (value, ':');
                if (sep)
                    snprintf (CIMISStationName, sizeof(CIMISStationName), sep+1);
                else
                    snprintf (CIMISStationName, sizeof(CIMISStationName),
                              "cimis.%1.4f,%1.4f",
                              CIMISLocation.latitude, CIMISLocation.longitude);

            } else {
                houselocation_enable (1);
                snprintf (CIMISStationName, sizeof(CIMISStationName), value);
            }

            CIMISAvailability = 5; // Spatial eto available only after 5 AM.

        } else if (echttp_option_match ("-reference=", argv[i], &value)) {

            Et0ReferenceDaily = atoi(value);

        } else if (echttp_option_match ("-index=", argv[i], &value)) {

            housecimis_select_index (value);

        } else if (echttp_option_present ("-d", argv[i])) {

            Debug = 1;
        }
    }
    if (!CIMISAppKey) {
        fprintf (stderr, "Missing CIMIS application key\n");
        exit(1);
    }
    if (CIMISStationName[0] <= 0) {
        fprintf (stderr, "Missing CIMIS station or location\n");
        exit (1);
    }

    if (CIMISPriority <= 0) {
        fprintf (stderr, "Invalid index priority argument\n");
        exit(2);
    }

    Et0ReferenceWeekly = Et0ReferenceDaily * 7;
    Et0ReferenceMonthly = Et0ReferenceDaily * 31;

    DEBUG ("Starting.\n");

    echttp_default ("-http-service=dynamic");
    argc = echttp_open (argc, argv);
    if (echttp_dynamic_port()) {
        static const char *path[] = {"waterindex:/cimis"};
        houseportal_initialize (argc, argv);
        houseportal_declare (echttp_port(4), path, 1);
    }

    housediscover_initialize (argc, argv);
    houselog_initialize ("cimis", argc, argv);
    houselog_sensor_initialize ("cimis", argc, argv);

    echttp_route_uri ("/cimis/set", housecimis_set);
    echttp_route_uri ("/cimis/status", housecimis_status);
    echttp_route_uri ("/cimis/history", housecimis_history);
    echttp_route_uri ("/cimis/refresh", housecimis_refresh);
    echttp_route_uri ("/cimis/rain", housecimis_rain);
    echttp_static_route ("/", "/usr/local/share/house/public");
    echttp_background (&housecimis_background);
    echttp_loop();
}

