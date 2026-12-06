package org.unixnu.aston.manager;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.database.MatrixCursor;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.IOException;

/**
 * Minimal read-only ContentProvider serving exported log files under files/shared-logs/ for Intent.ACTION_SEND.
 */
public final class LogFileProvider extends ContentProvider {
    public static final String AUTHORITY = "org.unixnu.aston.manager.provider";

    public static Uri uriFor(File sharedRoot, File target) throws IOException {
        String rootCanon = sharedRoot.getCanonicalPath();
        String targetCanon = target.getCanonicalPath();
        if (!targetCanon.startsWith(rootCanon + File.separator)) {
            throw new SecurityException("Refusing to expose file outside shared-logs");
        }
        String rel = targetCanon.substring(rootCanon.length() + 1).replace(File.separatorChar, '/');
        return Uri.parse("content://" + AUTHORITY + "/" + Uri.encode(rel, "/"));
    }

    private File resolveTarget(Uri uri) throws FileNotFoundException {
        if (getContext() == null) throw new FileNotFoundException("No context");
        File root = new File(getContext().getFilesDir(), "shared-logs");
        String rel = uri.getPath();
        if (rel == null || rel.length() <= 1) throw new FileNotFoundException("Empty path");
        rel = rel.substring(1);
        File candidate = new File(root, rel);
        try {
            String rootCanon = root.getCanonicalPath();
            String candCanon = candidate.getCanonicalPath();
            if (!candCanon.startsWith(rootCanon + File.separator) || !candidate.isFile()) {
                throw new FileNotFoundException("Invalid log URI");
            }
            return candidate;
        } catch (IOException e) {
            throw new FileNotFoundException(e.getMessage());
        }
    }

    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs, String sortOrder) {
        try {
            File file = resolveTarget(uri);
            String[] cols = projection != null ? projection : new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE};
            MatrixCursor mc = new MatrixCursor(cols, 1);
            Object[] row = new Object[cols.length];
            for (int i = 0; i < cols.length; i++) {
                if (OpenableColumns.DISPLAY_NAME.equals(cols[i])) row[i] = file.getName();
                else if (OpenableColumns.SIZE.equals(cols[i])) row[i] = file.length();
                else row[i] = null;
            }
            mc.addRow(row);
            return mc;
        } catch (FileNotFoundException e) {
            return null;
        }
    }

    @Override
    public String getType(Uri uri) {
        String path = uri.getPath();
        if (path != null && path.endsWith(".zip")) return "application/zip";
        return "text/plain";
    }

    @Override
    public ParcelFileDescriptor openFile(Uri uri, String mode) throws FileNotFoundException {
        if (!"r".equals(mode)) throw new SecurityException("Read-only provider");
        File file = resolveTarget(uri);
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY);
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        throw new UnsupportedOperationException();
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException();
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        throw new UnsupportedOperationException();
    }
}
