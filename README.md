# HouseCIMIS

## Overview

A micro service that interfaces with the CIMIS web API to get the daily Et0 and calculates daily, weekly and monthly watering indexes. These watering indexes are used by the [housesprinkler](https://github.com/pascal-fb-martin/housesprinkler) service.

CIMIS is the California Irrigation Management Information System, part of the California department of water and power. CIMIS provides water information used by farmers and covers most of the territory of California.

It is normal to run multiple watering index services simultaneously. Only the available index with the highest priority will be used. The benefit is resilience, in case one of the watering information sources becomes unavailable.

This project depends on [echttp](https://github.com/pascal-fb-martin/echttp) and [houseportal](https://github.com/pascal-fb-martin/houseportal). It accepts all standard options of echttp and the houseportal client runtime. See these two projects for more information.

This project is also an example of a minimal micro-service based on echttp and houseportal.

## Command line options.

The HouseCIMIS service is entirely configured from the command line. This is because there are only a handful of configuration items, and one of them (the access key) is confidential and must be accessible only on the local machine.

In addition to the echttp standard options, this service supports the following command line options:

* -key=STRING: the CIMIS API key. This is a mandatory argument, the software will not start without a key.
* -station=NUMBER[':' STRING]: the ID (and name) of the CIMIS station used for calculating Et0. This option triggers the use of the CIMIS station web API. The string portion is optional and can be used to provide a human friendly name for display and history: if the string is not present the software use "cimis.NUMBER".
* -location=STRING: a (user friendly) name of the location used for calculating Et0. This option triggers the use of the CIMIS geospatial web API. If the -longitude=NUMBER and -latitude=NUMBER options are both present, they set the coordinates for the CIMIS web API. Otherwise this service queries all clock services for the known GPS location.
* -location=STRING: the software will use the latitude and longitude provided by the [HouseClock](https://github.com/pascal-fb-martin/houseclock) service as the location used for calculating Et0. The string is used to provide a human friendly name for display and history (the software will not use the latitude and longitude returned by HouseClock to make up a name because of their variability).
* -priority=NUMBER: the priority to assign to this watering index. Default is 9.
* -reference=NUMBER: the reference _daily_ Et0, in 1/100 of an inch. Default is 21 (don't ask.. this seems to be a reasonable value for _my_ location).
* -index=daily|weekly|monthly: which watering index to return.
* -d: enables debug traces.

If neither the `-station` or `-location` argument is present, the software will not start. These two options should not be used simultaneously; if they are, the station option has precedence.

The access key must be obtained from the CIMIS web site. The station ID can be retrieved from the CIMIS web site. The reference could be the CIMIS Et0 value for the hottest day in the month of August of the latest year.

## Installation

To install, follow the steps below:

* Install git, openssl (libssl-dev).
* Install [echttp](https://github.com/pascal-fb-martin/echttp)
* Install [houseportal](https://github.com/pascal-fb-martin/houseportal)
* Clone this repository.
* make rebuild
* Edit file /etc/default/housecmis to set the shell variable OPTS with all the required arguments: --key and --station. Highly recommend to set --reference as well.
* sudo make install

## Interface

The HouseCIMIS service accepts the `/cmis/status` HTTP URL and returns the watering index information in the JSON format, for example:

```
{
  "host": "andresy",
  "timestamp": 1602561976,
  "waterindex": {
    "status": {
      "origin": "https://et.water.ca.gov/api/data",
      "state": "a",
      "type": "weekly",
      "index": 52,
      "received": 1730522922,
      "updated": 1730447322,
      "et0": 77,
      "et0Reference": 148
    }
  }
}
```

The timestamp field represents the time of the request, the host field represents the name of the server hosting this micro-service.

The origin field represent the URL used to obtain the index.

> [!NOTE]
> The state field is deprecated. Do not use. If the `received` field is present, the index is available.

The `index` field is a percentage (which can be above 100), the `received` field indicate when this index was obtained, and the `updated` field indicates an estimated time when the CIMIS site calculated the latest daily Et0 (basically, on the next day).

The `et0` value is the Et0 calculated from the daily requests to CIMIS. If the index type is `daily`, this is the raw value provided by CIMIS. If the index type is `weekly`, this is the sum of the last seven daily Et0 received. If the index type is `monthly`, this is the sum of the last 30 or 31 Et0 received.

The `et0Reference` value is the daily, weekly or monthly Et0 reference value derived from the `-reference` command line option.

The service also accepts the "/cmis/set?index=[daily|weekly|monthly]" request, which changes which index is returned by the "/cmis/ststus" request.

## Debian Packaging

The provided Makefile supports building private Debian packages. These are _not_ official packages:

- They do not follow all Debian policies.

- They are not built using Debian standard conventions and tools.

- The packaging is not separate from the upstream sources, and there is
  no source package.

To build a Debian package, use the `debian-package` target:

```
make debian-package
```

## Docker

The project supports a Docker container build, which was tested on an ARM board running Debian. To make it work, all the house containers should be run in host network mode (`--network host` option). This is because of the way [houseportal](https://github.com/pascal-fb-martin/houseportal) manages access to each service: using dynamically assigned ports does not mesh well with Docker's port mapping.

