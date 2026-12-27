/*
 * Hardware sensors (hw.sensors), with OpenBSD's structures and sysctl
 * interface.  Nothing polls them: a device's sensors are read when somebody
 * asks (sd->refresh), so they cost nothing the rest of the time.
 *
 * Devices install at attach, before there are readers, and never go away.
 */
#include <sys/systm.h>
#include <sys/lock.h>
#include <sys/time.h>
#include <sys/queue.h>
#include <sys/sensors.h>

static SLIST_HEAD(, ksensordev) sensordevs = SLIST_HEAD_INITIALIZER(sensordevs);
static int		nsensordev;
static struct spinlock	sensor_lock;	/* the values, while read or refreshed */

void
sensor_attach(struct ksensordev *sd, struct ksensor *s)
{
	struct ksensor *q, *last = NULL;

	SLIST_FOREACH(q, &sd->sensors_list, list)
		last = q;
	if (last == NULL)
		SLIST_INSERT_HEAD(&sd->sensors_list, s, list);
	else
		SLIST_INSERT_AFTER(last, s, list);
	s->numt = sd->maxnumt[s->type]++;
	sd->sensors_count++;
}

void
sensordev_install(struct ksensordev *sd)
{
	sd->num = nsensordev++;
	SLIST_INSERT_HEAD(&sensordevs, sd, list);
}

static struct ksensordev *
sensordev_find(int num)
{
	struct ksensordev *sd;

	SLIST_FOREACH(sd, &sensordevs, list)
		if (sd->num == num)
			return sd;
	return NULL;
}

int
sensors_sysctl_dev(int num, struct sensordev *out)
{
	struct ksensordev *sd = sensordev_find(num);

	if (sd == NULL)
		return ENOENT;
	memset(out, 0, sizeof(*out));
	out->num = sd->num;
	strlcpy(out->xname, sd->xname, sizeof(out->xname));
	memcpy(out->maxnumt, sd->maxnumt, sizeof(out->maxnumt));
	out->sensors_count = sd->sensors_count;
	return 0;
}

int
sensors_sysctl(int num, int type, int numt, struct sensor *out)
{
	struct ksensordev *sd = sensordev_find(num);
	struct ksensor *s;

	if (sd == NULL)
		return ENOENT;
	SLIST_FOREACH(s, &sd->sensors_list, list)
		if ((int)s->type == type && s->numt == numt)
			break;
	if (s == NULL)
		return ENOENT;
	memset(out, 0, sizeof(*out));
	spin_lock(&sensor_lock);
	if (sd->refresh != NULL)
		sd->refresh(sd);
	strlcpy(out->desc, s->desc, sizeof(out->desc));
	out->tv = s->tv;
	out->value = s->value;
	out->type = s->type;
	out->status = s->status;
	out->numt = s->numt;
	out->flags = s->flags;
	spin_unlock(&sensor_lock);
	return 0;
}
