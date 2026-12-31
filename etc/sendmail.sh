#!/bin/sh
# cron(8) mails what a job printed.  There is no mail here: it goes to the
# cron log instead.
exec logger -t cronjob -p cron.info
