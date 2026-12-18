import { aesGcmEncryptBlob } from "../../../src/client/crypto";
import type { BoardId } from "../../../src/lib/media-constants";
import type { CiphertextVariant } from "./admin-client";
import { buildDummyBlob, buildEe04TestPackedImage, buildTestPackedImage } from "./test-image";

/**
 * Encrypts both boards' synthetic packed test images under `bucketKey`, for
 * tests that only care about bucket-sharing/rotation mechanics (public-
 * buckets.test.ts, private-bucket-sharing.test.ts) and so don't need to
 * assert on displayed pixel content the way registration-and-image-
 * flow.test.ts does - every upload/reencrypt-image call now requires both
 * boards' variants (migrations/0019_image_board_variants.sql), so this is
 * the shared "just give me something valid for both" fixture.
 */
export async function buildBothBoardVariants(
  bucketKey: CryptoKey,
  opts: { croppedLabel?: string } = {}
): Promise<Partial<Record<BoardId, CiphertextVariant>>> {
  const ee02 = buildTestPackedImage();
  const ee04 = buildEe04TestPackedImage();
  const [ee02Packed, ee04Packed, thumb] = await Promise.all([
    aesGcmEncryptBlob(bucketKey, ee02.packed),
    aesGcmEncryptBlob(bucketKey, ee04.packed),
    aesGcmEncryptBlob(bucketKey, buildDummyBlob("thumb")),
  ]);
  // With `croppedLabel`, each board also gets a cropped source whose
  // plaintext is "e2e-test-<croppedLabel>-<board>".
  const cropped = async (board: BoardId) =>
    opts.croppedLabel ? { cropped: await aesGcmEncryptBlob(bucketKey, buildDummyBlob(`${opts.croppedLabel}-${board}`)) } : {};
  return {
    "ee02-13in3": { packedHash: ee02.packedHash, packed: ee02Packed, thumb, ...(await cropped("ee02-13in3")) },
    "ee04-7in3": { packedHash: ee04.packedHash, packed: ee04Packed, thumb, ...(await cropped("ee04-7in3")) },
    // Same bytes as ee02: the Worker never inspects packed contents, and the
    // 7.09" geometry differs only in size.
    "ee02-7in09": { packedHash: ee02.packedHash, packed: ee02Packed, thumb, ...(await cropped("ee02-7in09")) },
  };
}
