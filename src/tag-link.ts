// Links to some of a family's tags: ?family=tag36h11&ids=3,7-9. The app opens
// them ready to find those tags, and test-tags/ shows them.

import { DEFAULT_FAMILY, FAMILIES } from './detector';

export interface TagLink {
  /** Undefined if the link names a family that doesn't exist. */
  family?: string;
  /** IDs and ranges as people write them, e.g. "3, 7-9", or empty. */
  ids: string;
}

/** Reads a link's query string, or returns undefined if it has no tags. */
export function readTagLink(query: string): TagLink | undefined {
  const params = new URLSearchParams(query);
  const ids = entries(params.get('ids') ?? '').join(', ');
  const name = params.get('family');
  if (!name && !ids) return undefined;
  // Without a family, a link must still mean the same tags to everyone, so
  // this doesn't depend on the family last used.
  const family = name || DEFAULT_FAMILY;
  return { family: Object.hasOwn(FAMILIES, family) ? family : undefined, ids };
}

/** The query string that links to the given IDs, written as in `TagLink`. */
export function tagLinkQuery(family: string, ids: string): string {
  // Commas are allowed in queries, and easier to read than %2C.
  const list = encodeURIComponent(entries(ids).join(',')).replaceAll(
    '%2C',
    ','
  );
  return `?family=${encodeURIComponent(family)}&ids=${list}`;
}

function entries(ids: string): string[] {
  return ids
    .replace(/\s*-\s*/g, '-')
    .split(/[\s,]+/)
    .filter(Boolean);
}
